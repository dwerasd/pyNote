// W7 [feat-file] 파일 결속 - 열기·저장·다른 이름으로 저장·연결 끊기를 실제 CApplication + C_MAIN 위에서
// 본다. 원본은 tests/ui/test_file_open_save.py 다. 파일은 픽스처의 임시 폴더에만 쓰고, 대화상자는
// 픽스처의 대역이다.
#include <catch_amalgamated.hpp>

#include "CCardList.h"
#include "CTextEditor.h"
#include "pynote/harness/app_fixture.h"

#include "Resource.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/win32_harness.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

namespace
{
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	namespace fs = std::filesystem;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::send_message;
	using pynote::harness::literals::operator""_s;
	using E_EXTERNAL = C_DOCUMENT_PAGE::E_EXTERNAL_CHOICE;

	// 판정식에 긴 줄표를 직접 쓰면 Catch2 의 좁은 문자열화가 C4566 을 낸다.
	constexpr wchar_t WRITE_FAILED[] = L"카드 저장됨 · 파일 쓰기 실패 — 다시 시도";
	constexpr wchar_t NOT_WRITTEN[] = L"파일이 외부에서 변경되어 되쓰지 않았습니다";
	constexpr wchar_t RELOADED[] = L"파일에서 다시 읽음";
	constexpr wchar_t MISSING[] = L"결속 파일이 없습니다";
	constexpr wchar_t SEPARATOR[] = L" — ";

	fs::path write_bytes(const C_APP_FIXTURE& _Fixture, const std::wstring& _sName, const std::string& _sBytes)
	{
		const fs::path Path = _Fixture.Root() / _sName;
		std::ofstream Stream(Path, std::ios::binary | std::ios::trunc);
		REQUIRE(Stream.is_open());
		Stream.write(_sBytes.data(), static_cast<std::streamsize>(_sBytes.size()));
		return(fs::canonical(Path));
	}

	std::string read_bytes(const fs::path& _Path)
	{
		std::ifstream Stream(_Path, std::ios::binary);
		REQUIRE(Stream.is_open());
		return(std::string(std::istreambuf_iterator<char>(Stream), std::istreambuf_iterator<char>()));
	}

	std::string utf16le_with_bom(const std::wstring& _sText)
	{
		return("\xFF\xFE" + std::string(reinterpret_cast<const char*>(_sText.data()), _sText.size() * sizeof(wchar_t)));
	}

	void command(C_MAIN& _Window, int _nCommand)
	{
		send_message(_Window.m_hWnd, WM_COMMAND, MAKEWPARAM(_nCommand, 0), 0);
		C_APP_FIXTURE::Pump();
	}

	void open_file(C_APP_FIXTURE& _Fixture, C_MAIN& _Window, const fs::path& _Path)
	{
		_Fixture.OpenPick = _Path.native();
		command(_Window, IDM_OPEN_FILE);
	}

	// 원본 setPlainText 자리 - 전부 고른 뒤 친다. 줄바꿈은 '\r' 이다.
	void replace_text(C_MAIN& _Window, const std::wstring& _sText)
	{
		send_message(_Window.DocumentPage().EditorHwnd(), EM_SETSEL, 0, -1);
		C_APP_FIXTURE::Type(_Window, _sText);
		C_APP_FIXTURE::Pump();
	}

	std::wstring editor_text(C_MAIN& _Window)
	{
		return(_Window.DocumentPage().Editor().PlainText());
	}

	std::string card_in_editor(C_MAIN& _Window)
	{
		const auto& sCurrent = _Window.DocumentPage().CardList().Projection()->CurrentCardId();
		REQUIRE(_Window.DocumentPage().HasSession());
		REQUIRE(sCurrent);
		return(*sCurrent);
	}

	std::optional<domain::S_FILE_BINDING> binding(C_APP_FIXTURE& _Fixture, const std::string& _sCardId)
	{
		domain::S_FILE_BINDING Binding;
		if (_Fixture.App().Repositories().GetFileBinding(_sCardId, &Binding) != storage::E_REPO_RESULT::Ok)
		{
			return(std::nullopt);
		}
		return(Binding);
	}

	std::size_t card_count(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
	{
		std::vector<domain::S_CARD> Cards;
		REQUIRE(_Fixture.App().Repositories().ListCards(_sDocumentId, &Cards) == storage::E_REPO_RESULT::Ok);
		return(Cards.size());
	}

	std::wstring title(C_MAIN& _Window)
	{
		std::wstring Text(static_cast<std::size_t>(::GetWindowTextLengthW(_Window.m_hWnd)) + 1, L'\0');
		Text.resize(static_cast<std::size_t>(::GetWindowTextW(_Window.m_hWnd, Text.data(), static_cast<int>(Text.size()))));
		return(Text);
	}

	bool titled_with_file(C_MAIN& _Window, const std::wstring& _sFileName)
	{
		return(title(_Window).starts_with(_sFileName + SEPARATOR));
	}

	bool status_has(const C_MAIN& _Window, const std::wstring& _sText)
	{
		return(C_APP_FIXTURE::StatusText(_Window).find(_sText) != std::wstring::npos);
	}

	// 편집면 아래 상태 자리(원본 status_label)의 글자다.
	std::wstring footer_text(C_MAIN& _Window)
	{
		wchar_t Text[256]{};
		::GetWindowTextW(_Window.DocumentPage().StatusLabelHwnd(), Text, 256);
		return(Text);
	}
}

// 대응 원본: tests/ui/test_file_open_save.py::test_file_actions_own_ctrl_o_and_use_window_shortcut_context
// 단축키는 사용자 결정 전이라 보지 않는다 - 파일 메뉴의 항목 차례만 본다.
TEST_CASE("the file menu holds open save save-as and unbind in the original order", "[W7-file-binding]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	const HMENU hRoot = Fixture.Window(0).RuntimeMenu();
	HMENU hFile = nullptr;
	for (int nIndex = 0; nIndex < ::GetMenuItemCount(hRoot); ++nIndex)
	{
		wchar_t Text[64]{};
		::GetMenuStringW(hRoot, static_cast<UINT>(nIndex), Text, 64, MF_BYPOSITION);
		if (std::wstring(Text) == L"파일") { hFile = ::GetSubMenu(hRoot, nIndex); }
	}
	REQUIRE(hFile);
	int nOpen = -1;
	for (int nIndex = 0; nIndex < ::GetMenuItemCount(hFile); ++nIndex)
	{
		if (::GetMenuItemID(hFile, nIndex) == IDM_OPEN_FILE) { nOpen = nIndex; }
	}
	REQUIRE(nOpen >= 0);
	CHECK(::GetMenuItemID(hFile, nOpen + 1) == IDM_SAVE_CARD);
	CHECK(::GetMenuItemID(hFile, nOpen + 2) == IDM_SAVE_CARD_AS);
	CHECK(::GetMenuItemID(hFile, nOpen + 3) == IDM_UNBIND_FILE);
	CHECK((::GetMenuState(hFile, IDM_SAVE_CARD_AS, MF_BYCOMMAND) & (MF_GRAYED | MF_DISABLED)) == 0);
}

// 대응 원본: tests/ui/test_file_open_save.py::test_edited_save_rewrites_the_file_in_its_original_encoding_and_newline
TEST_CASE("an opened file is bound to one card and saving rewrites it in its own format", "[W7-file-binding][WTL-CAP-FB-002][WTL-CAP-FB-004]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const std::string sDocumentId = *Window.DocumentId();
	const std::string sOriginal = utf16le_with_bom(L"처음\r\n다음\r\n");
	const fs::path Path = write_bytes(Fixture, L"메모.txt", sOriginal);

	open_file(Fixture, Window, Path);

	CHECK(Fixture.nOpenPicks == 1);
	CHECK(card_count(Fixture, sDocumentId) == 1);
	const std::string sCardId = card_in_editor(Window);
	REQUIRE(binding(Fixture, sCardId));
	CHECK(editor_text(Window) == L"처음\n다음\n");
	CHECK(titled_with_file(Window, L"메모.txt"));

	// 고치지 않은 저장은 바이트를 바꾸지 않는다.
	const std::size_t nRevisions = Fixture.RevisionCount(sCardId);
	command(Window, IDM_SAVE_CARD);
	CHECK(read_bytes(Path) == sOriginal);
	CHECK(Fixture.RevisionCount(sCardId) == nRevisions);

	replace_text(Window, L"처음\r다음\r마지막\r");
	command(Window, IDM_SAVE_CARD);

	CHECK(read_bytes(Path) == utf16le_with_bom(L"처음\r\n다음\r\n마지막\r\n"));
	CHECK(Fixture.Card(sCardId).sBody == u8"처음\n다음\n마지막\n"_s);
	CHECK(Fixture.RevisionCount(sCardId) == nRevisions + 1);
	CHECK(status_has(Window, L"모든 변경 저장됨"));
	CHECK(footer_text(Window).starts_with(L"저장됨 "));
	CHECK(footer_text(Window).ends_with(L" · 파일 메모.txt"));
	CHECK(Fixture.nExternalAsks == 0);
	CHECK(Fixture.Messages.empty());

	// 원본 test_title_drops_the_file_name_when_the_editor_closes.
	command(Window, IDM_BACK);
	CHECK_FALSE(Window.DocumentPage().HasSession());
	CHECK_FALSE(titled_with_file(Window, L"메모.txt"));
}

// 대응 원본: tests/ui/test_file_open_save.py::test_file_write_failure_keeps_the_revision_and_retries_on_the_next_save
TEST_CASE("a failed file write leaves the user file intact and the next save retries it", "[W7-file-binding][WTL-CAP-FB-006]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const fs::path Path = write_bytes(Fixture, L"쓰기실패.txt", u8"원본\n"_s);
	open_file(Fixture, Window, Path);
	const std::string sCardId = card_in_editor(Window);
	const std::size_t nRevisions = Fixture.RevisionCount(sCardId);
	// 읽기 전용 대상은 원자 교체가 거부한다.
	REQUIRE(::SetFileAttributesW(Path.c_str(), FILE_ATTRIBUTE_READONLY));

	replace_text(Window, L"새 본문\r");
	command(Window, IDM_SAVE_CARD);

	CHECK(Fixture.RevisionCount(sCardId) == nRevisions + 1);
	CHECK(read_bytes(Path) == u8"원본\n"_s);
	CHECK(status_has(Window, WRITE_FAILED));
	CHECK(footer_text(Window).starts_with(WRITE_FAILED));
	for (const auto& Entry : fs::directory_iterator(Path.parent_path()))
	{
		CHECK(Entry.path().extension() != L".tmp");
	}

	REQUIRE(::SetFileAttributesW(Path.c_str(), FILE_ATTRIBUTE_NORMAL));
	command(Window, IDM_SAVE_CARD);

	CHECK(read_bytes(Path) == u8"새 본문\n"_s);
	CHECK(Fixture.RevisionCount(sCardId) == nRevisions + 1);
	CHECK(status_has(Window, L"모든 변경 저장됨"));
}

// 대응 원본: tests/ui/test_file_open_save.py::test_external_change_cancel_keeps_the_file_and_asks_again
// 덮어쓰기·다시 읽기·이탈 시 묻지 않기(원본의 같은 파일 세 시험)도 여기서 본다.
TEST_CASE("an externally changed file is only overwritten after the user says so", "[W7-file-binding][WTL-CAP-FB-008]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const fs::path Path = write_bytes(Fixture, L"외부.txt", u8"원본\n"_s);
	open_file(Fixture, Window, Path);
	const std::string sCardId = card_in_editor(Window);
	write_bytes(Fixture, L"외부.txt", u8"밖에서 바꿈\n"_s);

	replace_text(Window, L"내 본문\r");
	Fixture.ExternalChoice = E_EXTERNAL::Cancel;
	command(Window, IDM_SAVE_CARD);

	CHECK(Fixture.nExternalAsks == 1);
	CHECK(read_bytes(Path) == u8"밖에서 바꿈\n"_s);
	CHECK(Fixture.Card(sCardId).sBody == u8"내 본문\n"_s);
	CHECK(status_has(Window, NOT_WRITTEN));

	// 고치지 않아도 다음 저장은 다시 묻는다.
	command(Window, IDM_SAVE_CARD);
	CHECK(Fixture.nExternalAsks == 2);

	// 이탈의 자동 저장은 묻지도 덮어쓰지도 않는다.
	replace_text(Window, L"떠나며 저장\r");
	Fixture.ExternalChoice = E_EXTERNAL::Overwrite;
	command(Window, IDM_BACK);
	CHECK(Fixture.nExternalAsks == 2);
	CHECK(read_bytes(Path) == u8"밖에서 바꿈\n"_s);
	CHECK(Fixture.Card(sCardId).sBody == u8"떠나며 저장\n"_s);

	// 다시 열면 읽을지 묻는다. 유지(기본값)를 고른 뒤 저장해 덮어쓰기를 고른다.
	REQUIRE(Window.DocumentPage().OpenCard(sCardId));
	C_APP_FIXTURE::Pump();
	CHECK(Fixture.nReloadAsks == 1);
	command(Window, IDM_SAVE_CARD);
	CHECK(Fixture.nExternalAsks == 3);
	CHECK(read_bytes(Path) == u8"떠나며 저장\n"_s);

	// 다시 읽기: 파일은 그대로이고 편집면이 파일 본문의 미확정 세션이 된다.
	write_bytes(Fixture, L"외부.txt", u8"또 바꿈\n"_s);
	replace_text(Window, L"버릴 본문\r");
	Fixture.ExternalChoice = E_EXTERNAL::Reload;
	command(Window, IDM_SAVE_CARD);

	CHECK(Fixture.nExternalAsks == 4);
	CHECK(read_bytes(Path) == u8"또 바꿈\n"_s);
	CHECK(editor_text(Window) == L"또 바꿈\n");
	CHECK(Window.DocumentPage().HasDirtySession());
	CHECK(status_has(Window, RELOADED));
	CHECK(Fixture.Card(sCardId).sBody == u8"버릴 본문\n"_s);

	command(Window, IDM_SAVE_CARD);
	CHECK(Fixture.nExternalAsks == 4);
	CHECK(Fixture.Card(sCardId).sBody == u8"또 바꿈\n"_s);
	CHECK(read_bytes(Path) == u8"또 바꿈\n"_s);
}

// 대응 원본: tests/ui/test_file_open_save.py::test_reopening_a_card_offers_to_reload_the_changed_file
TEST_CASE("reopening a card offers to reload a changed file and reports a missing one", "[W7-file-binding]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const fs::path Path = write_bytes(Fixture, L"다시.txt", u8"원본\n"_s);
	open_file(Fixture, Window, Path);
	const std::string sCardId = card_in_editor(Window);
	CHECK(Fixture.nReloadAsks == 0);
	command(Window, IDM_BACK);
	write_bytes(Fixture, L"다시.txt", u8"바뀐 파일\n"_s);

	REQUIRE(Window.DocumentPage().OpenCard(sCardId));
	C_APP_FIXTURE::Pump();
	CHECK(Fixture.nReloadAsks == 1);
	CHECK(editor_text(Window) == L"원본\n");
	CHECK(read_bytes(Path) == u8"바뀐 파일\n"_s);

	command(Window, IDM_BACK);
	Fixture.bReloadChanged = true;
	REQUIRE(Window.DocumentPage().OpenCard(sCardId));
	C_APP_FIXTURE::Pump();
	CHECK(Fixture.nReloadAsks == 2);
	CHECK(editor_text(Window) == L"바뀐 파일\n");
	CHECK(Window.DocumentPage().HasDirtySession());
	CHECK(read_bytes(Path) == u8"바뀐 파일\n"_s);
	command(Window, IDM_SAVE_CARD);
	command(Window, IDM_BACK);

	// 없는 파일은 묻지 않고 알리며, 다음 저장이 다시 만든다.
	REQUIRE(fs::remove(Path));
	REQUIRE(Window.DocumentPage().OpenCard(sCardId));
	C_APP_FIXTURE::Pump();
	CHECK(Fixture.nReloadAsks == 2);
	CHECK(status_has(Window, MISSING));
	command(Window, IDM_SAVE_CARD);
	CHECK(read_bytes(Path) == u8"바뀐 파일\n"_s);
}

// 대응 원본: tests/ui/test_file_open_save.py::test_save_as_writes_the_new_path_and_leaves_the_previous_file
// 다른 카드의 경로 거절과 확정 실패의 결속 복원(원본의 같은 파일 두 시험)도 여기서 본다.
TEST_CASE("save as moves the binding to the new path and never writes the previous file", "[W7-file-binding][WTL-CAP-FB-009]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const std::string sOriginal = u8"첫 본문\r\n"_s;
	const fs::path First = write_bytes(Fixture, L"원본.txt", sOriginal);
	const fs::path Target = First.parent_path() / L"새 이름.md";
	open_file(Fixture, Window, First);
	const std::string sCardId = card_in_editor(Window);

	replace_text(Window, L"고친 본문\r");
	Fixture.SavePick = Target.native();
	command(Window, IDM_SAVE_CARD_AS);

	CHECK(Fixture.nSavePicks == 1);
	CHECK(Fixture.sSaveDefaultName == L"원본.txt");
	CHECK(read_bytes(Target) == u8"고친 본문\r\n"_s);
	CHECK(read_bytes(First) == sOriginal);
	CHECK(titled_with_file(Window, L"새 이름.md"));
	CHECK(Fixture.Messages.empty());

	// 다른 카드에 결속된 경로는 거절한다.
	const fs::path Second = write_bytes(Fixture, L"둘째.txt", u8"둘째\n"_s);
	open_file(Fixture, Window, Second);
	const std::string sSecondCard = card_in_editor(Window);
	REQUIRE(sSecondCard != sCardId);
	Fixture.SavePick = Target.native();
	command(Window, IDM_SAVE_CARD_AS);
	REQUIRE(Fixture.Messages.size() == 1);
	CHECK(Fixture.Messages.back().sTitle == L"다른 이름으로 저장 실패");
	CHECK(Fixture.Messages.back().sText == L"새 이름.md: 이미 다른 카드에 결속된 파일입니다.");
	CHECK(read_bytes(Target) == u8"고친 본문\r\n"_s);
	CHECK(titled_with_file(Window, L"둘째.txt"));

	// 확정하지 못하면 앞 결속으로 되돌리고 새 파일을 만들지 않는다.
	Fixture.Execute("CREATE TRIGGER fail_revision BEFORE INSERT ON card_revisions "
		"BEGIN SELECT RAISE(FAIL, 'injected'); END");
	const fs::path Third = First.parent_path() / L"셋째.txt";
	replace_text(Window, L"확정 안 되는 본문");
	Fixture.SavePick = Third.native();
	command(Window, IDM_SAVE_CARD_AS);

	REQUIRE(Fixture.Messages.size() == 2);
	CHECK(Fixture.Messages.back().sText == L"셋째.txt: 카드를 확정하지 못해 기록하지 않았습니다.");
	CHECK_FALSE(fs::exists(Third));
	CHECK(read_bytes(Second) == u8"둘째\n"_s);
	REQUIRE(binding(Fixture, sSecondCard));
	CHECK(titled_with_file(Window, L"둘째.txt"));
	Fixture.Execute("DROP TRIGGER fail_revision");
}

// 대응 원본: tests/ui/test_file_open_save.py::test_unbound_card_save_does_not_touch_the_file
TEST_CASE("after unbinding, saving leaves the file alone and a second unbind says so", "[W7-file-binding][WTL-CAP-FB-014]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const fs::path Path = write_bytes(Fixture, L"해제.txt", u8"본문\n"_s);
	open_file(Fixture, Window, Path);
	const std::string sCardId = card_in_editor(Window);

	command(Window, IDM_UNBIND_FILE);

	CHECK_FALSE(binding(Fixture, sCardId));
	CHECK_FALSE(titled_with_file(Window, L"해제.txt"));
	CHECK(Fixture.Messages.empty());
	replace_text(Window, L"바뀐 본문\r");
	command(Window, IDM_SAVE_CARD);
	CHECK(read_bytes(Path) == u8"본문\n"_s);
	CHECK(Fixture.Card(sCardId).sBody == u8"바뀐 본문\n"_s);

	command(Window, IDM_UNBIND_FILE);
	REQUIRE(Fixture.Messages.size() == 1);
	CHECK(Fixture.Messages.back().sTitle == L"파일 연결 끊기");
	CHECK(Fixture.Messages.back().sText == L"결속된 파일이 없습니다.");
	CHECK(Fixture.Messages.back().nIcon == MB_ICONINFORMATION);
}

// 대응 원본: tests/ui/test_file_open_save.py::test_reopening_from_another_document_routes_back_to_the_owner
TEST_CASE("opening an already bound path shows its card in the owning window", "[W7-file-binding][WTL-CAP-FB-011]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	C_MAIN& Owner = Fixture.Window(0);
	const std::string sOwnerDocument = *Owner.DocumentId();
	const fs::path Path = write_bytes(Fixture, L"교차.txt", u8"본문\n"_s);
	open_file(Fixture, Owner, Path);
	const std::string sCardId = card_in_editor(Owner);
	command(Owner, IDM_BACK);

	// 같은 창에서 다시 열면 카드를 더 만들지 않는다.
	open_file(Fixture, Owner, Path);
	CHECK(card_count(Fixture, sOwnerDocument) == 1);
	CHECK(card_in_editor(Owner) == sCardId);
	command(Owner, IDM_BACK);

	// 출처 필터에 가려 목록에 행이 없는 카드도 연다(원본 open_card 는 reveal_card 의 결과를 보지 않는다).
	Owner.DocumentPage().SetSourceFilter(domain::E_CARD_SOURCE::Paste);
	REQUIRE(Owner.DocumentPage().CardList().RowCount() == 0);
	open_file(Fixture, Owner, Path);
	CHECK(Owner.DocumentPage().HasSession());
	CHECK(editor_text(Owner).starts_with(L"본문"));
	CHECK(card_count(Fixture, sOwnerDocument) == 1);
	command(Owner, IDM_BACK);
	Owner.DocumentPage().SetSourceFilter(std::nullopt);

	REQUIRE(Fixture.App().CreateMainWindow());
	C_APP_FIXTURE::Pump();
	C_MAIN& Other = Fixture.Window(1);
	REQUIRE(*Other.DocumentId() != sOwnerDocument);
	Fixture.Fronted.clear();

	open_file(Fixture, Other, Path);

	CHECK(*Other.DocumentId() != sOwnerDocument);
	CHECK_FALSE(Other.DocumentPage().HasSession());
	CHECK(card_in_editor(Owner) == sCardId);
	CHECK(card_count(Fixture, sOwnerDocument) == 1);
	REQUIRE_FALSE(Fixture.Fronted.empty());
	CHECK(Fixture.Fronted.back() == Owner.m_hWnd);
}

// 대응 원본: tests/ui/test_file_open_save.py::test_empty_file_waits_for_the_first_card_and_writes_on_the_first_save
TEST_CASE("an empty file waits for the first card and is written only by a save", "[W7-file-binding][WTL-CAP-FB-012]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const std::string sDocumentId = *Window.DocumentId();
	const fs::path Before = write_bytes(Fixture, L"앞.txt", u8"앞 본문\n"_s);
	open_file(Fixture, Window, Before);
	const std::string sBeforeCard = card_in_editor(Window);
	const fs::path Path = write_bytes(Fixture, L"빈파일.txt", std::string{});

	open_file(Fixture, Window, Path);

	CHECK_FALSE(Window.DocumentPage().HasSession());
	CHECK(editor_text(Window).empty());
	CHECK(card_count(Fixture, sDocumentId) == 1);
	CHECK_FALSE(titled_with_file(Window, L"앞.txt"));

	C_APP_FIXTURE::Type(Window, L"첫 카드");
	C_APP_FIXTURE::Pump();
	const std::string sCardId = card_in_editor(Window);
	REQUIRE(sCardId != sBeforeCard);
	const auto Bound = binding(Fixture, sCardId);
	REQUIRE(Bound);
	CHECK_FALSE(Bound->sSyncedHash);
	CHECK(read_bytes(Path).empty());
	CHECK(titled_with_file(Window, L"빈파일.txt"));

	command(Window, IDM_SAVE_CARD);
	CHECK(read_bytes(Path) == u8"첫 카드"_s);
	CHECK(read_bytes(Before) == u8"앞 본문\n"_s);
}

// 대응 원본: tests/ui/test_file_open_save.py::test_pending_binding_is_discarded_when_leaving_the_page
// 공백 파일의 안내(test_whitespace_only_file_shows_the_replacement_notice)도 여기서 본다.
TEST_CASE("a pending binding is dropped on leaving and the blank file stays untouched", "[W7-file-binding]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const fs::path Path = write_bytes(Fixture, L"공백.txt", "   \n\n");

	open_file(Fixture, Window, Path);
	CHECK(status_has(Window, L"원본 공백 내용은 첫 저장 때 대체됩니다"));

	REQUIRE(Window.ApproveDocumentLeave());
	C_APP_FIXTURE::Type(Window, L"다른 글");
	C_APP_FIXTURE::Pump();
	const std::string sCardId = card_in_editor(Window);
	CHECK_FALSE(binding(Fixture, sCardId));
	command(Window, IDM_SAVE_CARD);
	CHECK(read_bytes(Path) == "   \n\n");
}

// 대응 원본: tests/ui/test_file_open_save.py::test_rejected_file_can_be_imported_as_a_copy_without_binding
TEST_CASE("a file that cannot be bound is only ever imported as a copy", "[W7-file-binding][WTL-CAP-FB-017]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const std::string sDocumentId = *Window.DocumentId();
	const std::string sOriginal("\x00\x01 binary\n", 10);
	const fs::path Path = write_bytes(Fixture, L"이진.bin", sOriginal);

	open_file(Fixture, Window, Path);
	CHECK(Fixture.nCopyAsks == 1);
	CHECK(card_count(Fixture, sDocumentId) == 0);

	Fixture.bCopyImport = true;
	open_file(Fixture, Window, Path);
	CHECK(Fixture.nCopyAsks == 2);
	CHECK(card_count(Fixture, sDocumentId) == 1);
	CHECK_FALSE(binding(Fixture, card_in_editor(Window)));
	CHECK(read_bytes(Path) == sOriginal);
	CHECK(Fixture.Messages.empty());
}
