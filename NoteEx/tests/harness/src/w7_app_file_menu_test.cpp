#include <catch_amalgamated.hpp>

#include "pynote/harness/app_fixture.h"

#include "CCardList.h"
#include "Resource.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/platform/win32_device_settings.h"

#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

// 파일 메뉴의 내보내기·DB 백업·복원, 카드 메뉴 내보내기, 첫 실행 안내와 도움말 메뉴를 실제
// 애플리케이션 창에서 본다. 대화상자는 픽스처의 대역이고 파일은 픽스처의 임시 폴더에만 생긴다.

namespace
{
	namespace fs = std::filesystem;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::literals::operator""_s;

	std::string read_bytes(const fs::path& _Path)
	{
		std::ifstream In(_Path, std::ios::binary);
		return(std::string(std::istreambuf_iterator<char>(In), std::istreambuf_iterator<char>()));
	}

	void command(C_MAIN& _Window, UINT _nId)
	{
		::SendMessageW(_Window.m_hWnd, WM_COMMAND, MAKEWPARAM(_nId, 0), 0);
	}

	void click_row(C_MAIN& _Window, std::size_t _nRow, WPARAM _nModifiers = 0)
	{
		C_CARD_LIST& List = _Window.DocumentPage().CardList();
		const HWND hList = _Window.DocumentPage().CardListHwnd();
		const auto Row = List.RowRectDip(_nRow);
		const int nDpi = static_cast<int>(::GetDpiForWindow(hList));
		const LPARAM Point = MAKELPARAM(::MulDiv(Row.nLeft + Row.nWidth / 2, nDpi, 96),
			::MulDiv(Row.nTop + Row.nHeight / 2, nDpi, 96));
		::SendMessageW(hList, WM_LBUTTONDOWN, MK_LBUTTON | _nModifiers, Point);
		::SendMessageW(hList, WM_LBUTTONUP, _nModifiers, Point);
		C_APP_FIXTURE::Pump();
	}

	// 현재 행의 컨텍스트 메뉴를 키보드 경로로 열고 "파일로 내보내기" 를 고른다.
	void choose_card_export(C_MAIN& _Window)
	{
		_Window.DocumentPage().CardList().SetContextMenuExecutor([](HMENU _hMenu, POINT) -> UINT
		{
			for (int i = 0; i < ::GetMenuItemCount(_hMenu); ++i)
			{
				wchar_t szText[64] = {};
				::GetMenuStringW(_hMenu, i, szText, 64, MF_BYPOSITION);
				if (std::wstring(szText) == L"파일로 내보내기") { return(::GetMenuItemID(_hMenu, i)); }
			}
			return(0);
		});
		::SendMessageW(_Window.DocumentPage().CardListHwnd(), WM_CONTEXTMENU,
			reinterpret_cast<WPARAM>(_Window.DocumentPage().CardListHwnd()), MAKELPARAM(-1, -1));
		C_APP_FIXTURE::Pump();
	}

	std::wstring window_text(HWND _hWnd)
	{
		std::wstring sText(static_cast<std::size_t>(::GetWindowTextLengthW(_hWnd)) + 1, L'\0');
		::GetWindowTextW(_hWnd, sText.data(), static_cast<int>(sText.size()));
		sText.pop_back();
		return(sText);
	}

	// 백업·복원 결과 DB 의 카드 수.
	std::size_t card_count(const fs::path& _Database, const std::string& _sDocumentId)
	{
		const auto u8Path = _Database.u8string();
		storage::C_DATABASE Database;
		REQUIRE(Database.Open(std::string(u8Path.begin(), u8Path.end())));
		storage::C_REPOSITORIES Repositories(Database);
		std::vector<pynote::core::domain::S_CARD> Cards;
		REQUIRE(Repositories.ListCards(_sDocumentId, &Cards) == storage::E_REPO_RESULT::Ok);
		return(Cards.size());
	}
}

// 대응 원본: tests/ui/test_card_drag.py::test_export_menu_writes_selected_cards_to_one_file
TEST_CASE("PLAN-W7-0021 the card menu export writes the selected cards to one file", "[W7-file-menu][PLAN-W7-0021][WTL-CAP-FI-067]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocumentId = Fixture.CreateDocument(u8"내보내기"_s, 1);
	const std::string sFirst = Fixture.CreateCard(sDocumentId, "first");
	const std::string sSecond = Fixture.CreateCard(sDocumentId, "second");
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	Window.DocumentPage().SetMultiSelectionEnabled(true);
	const fs::path Single = Fixture.Root() / L"single.txt";
	const fs::path Both = Fixture.Root() / L"cards.txt";
	Fixture.FileAnswers = { S_PICKED_FILE{ Single.native(), 0 }, S_PICKED_FILE{ Both.native(), 0 } };

	const auto Rows = Window.DocumentPage().CardList().Projection();
	REQUIRE(Rows->CardAt(0) != nullptr);
	const std::string sRowZeroBody = Rows->CardAt(0)->sBody;
	click_row(Window, 0);
	choose_card_export(Window);
	CHECK(read_bytes(Single) == sRowZeroBody);

	click_row(Window, 0);
	click_row(Window, 1, MK_CONTROL);
	REQUIRE(Rows->SelectedCardIds().size() == 2);
	choose_card_export(Window);
	// 선택 순서가 아니라 위치 순서이고 구분은 빈 줄 하나다.
	CHECK(read_bytes(Both) == "first\n\nsecond");
	CHECK_FALSE(Fixture.Card(sFirst).nDeletedAtUs);
	CHECK_FALSE(Fixture.Card(sSecond).nDeletedAtUs);
	CHECK(Fixture.nNewlineAsks == 0);
	CHECK(Fixture.Messages.empty());
}

// 대응 원본: tests/ui/test_card_drag.py::test_export_default_filename_and_suffix_completion
TEST_CASE("PLAN-W7-0022 the card export proposes a timestamped name and completes the suffix", "[W7-file-menu][PLAN-W7-0022]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocumentId = Fixture.CreateDocument(u8"내보내기"_s, 1);
	const std::string sCardId = Fixture.CreateCard(sDocumentId, "export");
	Fixture.Start();
	const fs::path Bare = Fixture.Root() / L"card-export";
	Fixture.FileAnswers = { S_PICKED_FILE{ Bare.native(), 1 } };

	click_row(Fixture.Window(0), 0);
	choose_card_export(Fixture.Window(0));

	const std::time_t nSeconds = static_cast<std::time_t>(Fixture.Card(sCardId).nCreatedAtUs / 1000000);
	std::tm Local{};
	REQUIRE(::localtime_s(&Local, &nSeconds) == 0);
	wchar_t szExpected[64] = {};
	std::wcsftime(szExpected, 64, L"%Y%m%d_%H%M%S", &Local);
	REQUIRE(Fixture.FilePicks.size() == 1);
	CHECK(Fixture.FilePicks[0].bSave);
	CHECK(Fixture.FilePicks[0].sTitle == L"카드 파일로 내보내기");
	CHECK(Fixture.FilePicks[0].sInitialPath == L"pyNote_카드_" + std::wstring(szExpected) + L".txt");
	REQUIRE(Fixture.FilePicks[0].Filters.size() == 2);
	CHECK(Fixture.FilePicks[0].Filters[0].first == L"텍스트 파일 (*.txt)");
	CHECK(Fixture.FilePicks[0].Filters[1].first == L"Markdown (*.md)");
	CHECK(read_bytes(fs::path(Bare).concat(L".md")) == "export");
	CHECK_FALSE(fs::exists(Bare));
}

// 대응 원본: 없음. 원본의 _export_active_document 에는 창 수준 시험이 없다. pytest node ID 는 존재하지 않는다.
TEST_CASE("W7 the file menu exports the active document with the chosen newline", "[W7-file-menu][WTL-CAP-PD-037][WTL-CAP-FI-021]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocumentId = Fixture.CreateDocument(u8"내보내기"_s, 1);
	Fixture.CreateCard(sDocumentId, u8"첫 줄\n둘째 줄"_s);
	Fixture.CreateCard(sDocumentId, "second");
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const fs::path Folder = Fixture.Root() / L"새 폴더";
	const fs::path Target = Folder / L"문서.txt";
	const std::string sLf = u8"첫 줄\n둘째 줄\n\nsecond"_s;

	// 이름을 고르지 않거나 줄바꿈 상자를 취소하면 아무것도 쓰지 않는다.
	command(Window, IDM_EXPORT_TEXT);
	CHECK(Fixture.nNewlineAsks == 0);
	Fixture.NewlineAnswer = std::nullopt;
	Fixture.FileAnswers = { S_PICKED_FILE{ (Folder / L"문서").native(), 0 } };
	command(Window, IDM_EXPORT_TEXT);
	CHECK(Fixture.nNewlineAsks == 1);
	CHECK_FALSE(fs::exists(Folder));

	Fixture.NewlineAnswer = true;
	Fixture.FileAnswers = { S_PICKED_FILE{ (Folder / L"문서").native(), 0 } };
	command(Window, IDM_EXPORT_TEXT);
	CHECK(Fixture.FilePicks.back().sTitle == L"TXT/Markdown 내보내기");
	CHECK(Fixture.FilePicks.back().sInitialPath.empty());
	CHECK(read_bytes(Target) == u8"첫 줄\r\n둘째 줄\r\n\r\nsecond"_s);

	// 기존 파일은 새 내용으로 덮는다.
	Fixture.NewlineAnswer = false;
	Fixture.FileAnswers = { S_PICKED_FILE{ Target.native(), 0 } };
	command(Window, IDM_EXPORT_TEXT);
	CHECK(read_bytes(Target) == sLf);
	CHECK(Fixture.Messages.empty());

	Fixture.FileAnswers = { S_PICKED_FILE{ (Folder / L"문서.log").native(), 0 } };
	command(Window, IDM_EXPORT_TEXT);
	REQUIRE(Fixture.Messages.size() == 1);
	CHECK(Fixture.Messages[0].sTitle == L"내보내기 실패");
	CHECK(Fixture.Messages[0].sText == L"TXT 또는 Markdown(.txt, .md) 파일만 내보낼 수 있습니다.");
	CHECK_FALSE(fs::exists(Folder / L"문서.log"));
}

// 대응 원본: 없음. 원본의 _create_backup 에는 창 수준 시험이 없다. pytest node ID 는 존재하지 않는다.
TEST_CASE("W7 the backup menu writes a verified copy and never overwrites one", "[W7-file-menu][WTL-CAP-FI-022]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocumentId = Fixture.CreateDocument(u8"백업"_s, 1);
	Fixture.CreateCard(sDocumentId, "one");
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const fs::path Target = Fixture.Root() / L"백업본.sqlite3";
	Fixture.FileAnswers = { S_PICKED_FILE{ Target.native(), 0 } };

	command(Window, IDM_CREATE_BACKUP);

	REQUIRE(Fixture.FilePicks.size() == 1);
	CHECK(Fixture.FilePicks[0].bSave);
	CHECK(Fixture.FilePicks[0].sTitle == L"DB 백업 만들기");
	CHECK(Fixture.FilePicks[0].sInitialPath ==
		fs::path(Fixture.Locations().Database).replace_extension(L".backup.sqlite3").native());
	CHECK(Fixture.Messages.empty());
	CHECK(card_count(Target, sDocumentId) == 1);

	const std::string sBefore = read_bytes(Target);
	Fixture.FileAnswers = { S_PICKED_FILE{ Target.native(), 0 } };
	command(Window, IDM_CREATE_BACKUP);
	REQUIRE(Fixture.Messages.size() == 1);
	CHECK(Fixture.Messages[0].sTitle == L"백업 실패");
	CHECK(Fixture.Messages[0].sText == L"기존 백업을 덮어쓰지 않습니다: " + Target.native());
	CHECK(read_bytes(Target) == sBefore);
}

// 대응 원본: 없음. 원본의 _restore_backup_to_file 에는 창 수준 시험이 없다. pytest node ID 는 존재하지 않는다.
TEST_CASE("W7 the restore menu writes a new database and leaves existing files alone", "[W7-file-menu][WTL-CAP-FI-023]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocumentId = Fixture.CreateDocument(u8"복원"_s, 1);
	Fixture.CreateCard(sDocumentId, "one");
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const fs::path Backup = Fixture.Root() / L"b.sqlite3";
	const fs::path Restored = Fixture.Root() / L"restored.sqlite3";
	const fs::path Existing = Fixture.Root() / L"기존.sqlite3";
	const fs::path Broken = Fixture.Root() / L"broken.sqlite3";
	Fixture.FileAnswers = { S_PICKED_FILE{ Backup.native(), 0 } };
	command(Window, IDM_CREATE_BACKUP);
	Fixture.CreateCard(sDocumentId, "after backup");
	std::ofstream(Existing, std::ios::binary) << "keep";
	std::ofstream(Broken, std::ios::binary) << "not a database";
	Fixture.FilePicks.clear();

	Fixture.FileAnswers = { S_PICKED_FILE{ Backup.native(), 0 }, S_PICKED_FILE{ Restored.native(), 0 } };
	command(Window, IDM_RESTORE_BACKUP);
	REQUIRE(Fixture.FilePicks.size() == 2);
	CHECK_FALSE(Fixture.FilePicks[0].bSave);
	CHECK(Fixture.FilePicks[0].sTitle == L"복원할 DB 백업");
	CHECK(Fixture.FilePicks[1].bSave);
	CHECK(Fixture.FilePicks[1].sTitle == L"검증된 백업을 새 DB 파일로 복원");
	CHECK(Fixture.Messages.empty());
	CHECK(card_count(Restored, sDocumentId) == 1);

	Fixture.FileAnswers = { S_PICKED_FILE{ Backup.native(), 0 }, S_PICKED_FILE{ Existing.native(), 0 } };
	command(Window, IDM_RESTORE_BACKUP);
	REQUIRE(Fixture.Messages.size() == 1);
	CHECK(Fixture.Messages[0].sTitle == L"백업 복원 실패");
	CHECK(Fixture.Messages[0].sText == L"기존 데이터베이스를 덮어쓰지 않습니다: " + Existing.native());
	CHECK(read_bytes(Existing) == "keep");

	// 열려 있는 DB 도 기존 파일이라 거절된다.
	Fixture.FileAnswers = { S_PICKED_FILE{ Backup.native(), 0 },
		S_PICKED_FILE{ Fixture.Locations().Database.native(), 0 } };
	command(Window, IDM_RESTORE_BACKUP);
	REQUIRE(Fixture.Messages.size() == 2);
	CHECK(Fixture.Messages[1].sTitle == L"백업 복원 실패");
	std::vector<pynote::core::domain::S_CARD> Cards;
	REQUIRE(Fixture.App().Repositories().ListCards(sDocumentId, &Cards) == storage::E_REPO_RESULT::Ok);
	CHECK(Cards.size() == 2);

	// 검증에 실패하면 대상을 묻지 않는다.
	Fixture.FilePicks.clear();
	Fixture.FileAnswers = { S_PICKED_FILE{ Broken.native(), 0 } };
	command(Window, IDM_RESTORE_BACKUP);
	CHECK(Fixture.FilePicks.size() == 1);
	REQUIRE(Fixture.Messages.size() == 3);
	CHECK(Fixture.Messages[2].sTitle == L"백업 검증 실패");
}

// 대응 원본: 없음. 원본의 _show_first_run_notice·_show_data_location·_show_licenses 에는 창 수준 시험이 없다. pytest node ID 는 존재하지 않는다.
TEST_CASE("W7 the first run shows the notice once and the help menu reports it again", "[W7-file-menu][WTL-CAP-FI-014][WTL-CAP-FI-032][WTL-CAP-FI-033]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	const std::wstring sNotice = L"처음 사용 안내 \u2014 ‘위치’는 문서 안에서 이동 가능한 현재 순서이고, "
		L"‘기록 #’은 바뀌지 않는 최초 생성 순번입니다. 사용자 데이터: " + Fixture.Locations().Database.native();
	{
		C_MAIN& Window = Fixture.Window(0);
		const HWND hNotice = Window.NoticeHwnd();
		REQUIRE(hNotice != nullptr);
		CHECK(::IsWindowVisible(hNotice));
		CHECK(window_text(hNotice) == sNotice);
		RECT Notice{};
		RECT List{};
		::GetWindowRect(hNotice, &Notice);
		::GetWindowRect(Window.DocumentPage().CardListHwnd(), &List);
		CHECK(Notice.bottom > Notice.top);
		CHECK(List.top >= Notice.bottom);
		bool bShown = false;
		CHECK(Fixture.App().Settings().GetBool("first_run/guide_shown", &bShown));
		CHECK(bShown);
		REQUIRE(Fixture.App().CreateMainWindow());
		C_APP_FIXTURE::Pump();
		CHECK(Fixture.Window(1).NoticeHwnd() == nullptr);
	}
	Fixture.Stop();
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	CHECK(Window.NoticeHwnd() == nullptr);
	CHECK(Fixture.Messages.empty());

	command(Window, IDM_FIRST_RUN_GUIDE);
	command(Window, IDM_DATA_LOCATION);
	command(Window, IDM_LICENSES);
	REQUIRE(Fixture.Messages.size() == 3);
	CHECK(Fixture.Messages[0].sTitle == L"pyNote 처음 사용 안내");
	CHECK(Fixture.Messages[0].sText == sNotice);
	CHECK(Fixture.Messages[0].nIcon == MB_ICONINFORMATION);
	CHECK(Fixture.Messages[0].hParent == Window.m_hWnd);
	CHECK(Fixture.Messages[1].sTitle == L"사용자 데이터 위치");
	CHECK(Fixture.Messages[1].sText == Fixture.Locations().Database.native());
	CHECK(Fixture.Messages[2].sTitle == L"오픈소스 라이선스");
	CHECK(Fixture.Messages[2].sText.find(L"THIRD_PARTY_NOTICES.md") != std::wstring::npos);
}

// 대응 원본: 없음. 원본은 QInputDialog.getItem 을 그대로 쓴다. pytest node ID 는 존재하지 않는다.
TEST_CASE("W7 the newline box returns the chosen format and nothing when cancelled", "[W7-file-menu]")
{
	struct S_DRIVER
	{
		static int& Choice() { static int nChoice = 0; return(nChoice); }
		static void CALLBACK Tick(HWND, UINT, UINT_PTR _nTimer, DWORD)
		{
			const HWND hDialog = ::FindWindowW(L"#32770", L"줄바꿈 형식");
			DWORD nProcess = 0;
			if (!hDialog || !::GetWindowThreadProcessId(hDialog, &nProcess) ||
				nProcess != ::GetCurrentProcessId()) { return; }
			::KillTimer(nullptr, _nTimer);
			// -1 은 취소, 그 밖은 고를 항목이다(0 은 기본 선택 그대로).
			if (Choice() > 0) { ::SendDlgItemMessageW(hDialog, 102, CB_SETCURSEL, Choice(), 0); }
			::PostMessageW(hDialog, WM_COMMAND, Choice() < 0 ? IDCANCEL : IDOK, 0);
		}
	};
	const auto run = [](int _nChoice)
	{
		S_DRIVER::Choice() = _nChoice;
		REQUIRE(::SetTimer(nullptr, 0, 50, &S_DRIVER::Tick) != 0);
		return(PickNewlineWithDialog(nullptr));
	};
	CHECK(run(0) == std::optional<bool>(false));
	CHECK(run(1) == std::optional<bool>(true));
	CHECK(run(-1) == std::nullopt);
}
