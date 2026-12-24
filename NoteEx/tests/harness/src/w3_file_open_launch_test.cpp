#include <catch_amalgamated.hpp>

// 기동 인자·두 번째 실행이 넘긴 경로를 여는 시험이다. 실제 CApplication + C_MAIN 위에서 보며
// 원본은 tests/ui/test_file_open_launch.py 다. 파일은 픽스처의 임시 폴더에만 쓰고, 대화상자는
// 픽스처의 대역이다.
#include "CCardList.h"
#include "CTextEditor.h"
#include "pynote/harness/app_fixture.h"

#include "Resource.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/win32_harness.h"

#include <sqlite3/sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#pragma comment(lib, "NoteExCore")

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	namespace fs = std::filesystem;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::send_message;
	using pynote::harness::literals::operator""_s;

	// path::string() 은 ANSI 코드 페이지로 접는다 - core·platform 이 받는 것은 UTF-8 이라
	// 한글 파일명이 그대로 실패한다(실측). 경로의 좁은 표현은 전부 이 함수를 거친다.
	std::string utf8_path(const fs::path& _Path)
	{
		const std::u8string sValue = _Path.u8string();
		return(std::string(sValue.begin(), sValue.end()));
	}

	fs::path write_bytes(const C_APP_FIXTURE& _Fixture, const std::wstring& _sName, const std::string& _sBytes)
	{
		const fs::path Path = _Fixture.Root() / _sName;
		std::ofstream Stream(Path, std::ios::binary | std::ios::trunc);
		REQUIRE(Stream.is_open());
		Stream.write(_sBytes.data(), static_cast<std::streamsize>(_sBytes.size()));
		Stream.close();
		return(fs::canonical(Path));
	}

	std::string read_bytes(const fs::path& _Path)
	{
		std::ifstream Stream(_Path, std::ios::binary);
		REQUIRE(Stream.is_open());
		return(std::string(std::istreambuf_iterator<char>(Stream), std::istreambuf_iterator<char>()));
	}

	// OpenPath 뒤의 창 은퇴·종료 포스트까지 처리한다.
	bool open_path(C_APP_FIXTURE& _Fixture, const fs::path& _Path)
	{
		const bool bOpened = _Fixture.App().OpenPath(_Path.native());
		C_APP_FIXTURE::Pump();
		return(bOpened);
	}

	std::string card_in_editor(C_MAIN& _Window)
	{
		REQUIRE(_Window.DocumentPage().HasSession());
		const auto& sCurrent = _Window.DocumentPage().CardList().Projection()->CurrentCardId();
		REQUIRE(sCurrent);
		return(*sCurrent);
	}

	std::size_t card_count(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
	{
		std::vector<domain::S_CARD> Cards;
		REQUIRE(_Fixture.App().Repositories().ListCards(_sDocumentId, &Cards) == storage::E_REPO_RESULT::Ok);
		return(Cards.size());
	}

	int binding_count(C_APP_FIXTURE& _Fixture)
	{
		sqlite3_stmt* pStatement = nullptr;
		REQUIRE(::sqlite3_prepare_v2(_Fixture.App().Database().Handle(),
			"SELECT COUNT(*) FROM card_file_bindings", -1, &pStatement, nullptr) == SQLITE_OK);
		REQUIRE(::sqlite3_step(pStatement) == SQLITE_ROW);
		const int nValue = ::sqlite3_column_int(pStatement, 0);
		::sqlite3_finalize(pStatement);
		return(nValue);
	}
}

TEST_CASE("W3-FB-201 a new bindable file makes one window one card and one binding row",
	"[W3-file-binding][FS-port]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	const std::string sBytes = "\xEB\xB3\xB8\xEB\xAC\xB8 \xED\x95\x98\xEB\x82\x98\r\n";
	const auto Path = write_bytes(Fixture, L"결속.txt", sBytes);

	REQUIRE(open_path(Fixture, Path));

	REQUIRE(Fixture.WindowCount() == 2);
	REQUIRE(Fixture.Messages.empty());
	C_MAIN& Window = Fixture.Window(1);
	const std::string sCardId = card_in_editor(Window);
	REQUIRE_FALSE(Fixture.Fronted.empty());
	REQUIRE(Fixture.Fronted.back() == Window.m_hWnd);
	REQUIRE(binding_count(Fixture) == 1);
	REQUIRE(card_count(Fixture, *Window.DocumentId()) == 1);

	domain::S_FILE_BINDING Binding;
	REQUIRE(Fixture.App().Repositories().GetFileBinding(sCardId, &Binding) == storage::E_REPO_RESULT::Ok);
	std::string sExpectedPath;
	std::string sExpectedKey;
	REQUIRE(pynote::platform::ResolveBindingPath(utf8_path(Path), &sExpectedPath, &sExpectedKey));
	REQUIRE(Binding.sPath == sExpectedPath);
	REQUIRE(Binding.sPathKey == sExpectedKey);
	REQUIRE(Binding.sEncoding == "utf-8");
	REQUIRE_FALSE(Binding.bBom);
	REQUIRE(Binding.eNewline == domain::E_NEWLINE_KIND::Crlf);
	REQUIRE(Binding.bTrailingNewline);
	// synced_size 는 stat 의 크기가 아니라 방금 읽은 바이트 길이다(원본 document_page.py:886).
	REQUIRE(Binding.nSyncedSize == static_cast<std::int64_t>(sBytes.size()));
	REQUIRE(Binding.sSyncedHash == app::HashBytes(std::span(
		reinterpret_cast<const std::uint8_t*>(sBytes.data()), sBytes.size())));
	// 앱의 시계는 바꿔 끼울 수 없다 - 결속 시각과 동기 시각이 같은 값인 것만 본다(원본 878~890).
	REQUIRE(Binding.nBoundAtUs > 0);
	REQUIRE(Binding.nSyncedAtUs == Binding.nBoundAtUs);
	REQUIRE(Binding.nSyncedMtimeNs.has_value());

	// 카드는 정확히 한 장이고 본문은 줄끝을 정규화한 텍스트다 - CRLF 가 LF 로 접힌다
	// (split=false, Import).
	const domain::S_CARD Card = Fixture.Card(sCardId);
	REQUIRE(Card.sBody == "\xEB\xB3\xB8\xEB\xAC\xB8 \xED\x95\x98\xEB\x82\x98\n");
	REQUIRE(Card.eSource == domain::E_CARD_SOURCE::Import);
	REQUIRE(read_bytes(Path) == sBytes);
}

TEST_CASE("W3-FB-202 an already bound path routes to the owning card without a new window",
	"[W3-file-binding][FS-port][WTL-CAP-FB-010]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	const auto Path = write_bytes(Fixture, L"재사용.txt", u8"본문\n"_s);
	REQUIRE(open_path(Fixture, Path));
	const std::string sCardId = card_in_editor(Fixture.Window(1));
	const std::string sDocumentId = *Fixture.Window(1).DocumentId();
	REQUIRE(Fixture.App().CreateMainWindow());
	C_APP_FIXTURE::Pump();
	REQUIRE(Fixture.WindowCount() == 3);
	Fixture.Fronted.clear();

	// 두 번째 배달은 창을 만들지 않고 소유 창으로 라우팅한다(원본 app.py:672~683).
	REQUIRE(open_path(Fixture, Path));

	REQUIRE(Fixture.WindowCount() == 3);
	REQUIRE(card_in_editor(Fixture.Window(1)) == sCardId);
	REQUIRE_FALSE(Fixture.Fronted.empty());
	REQUIRE(Fixture.Fronted.back() == Fixture.Window(1).m_hWnd);
	REQUIRE(Fixture.Messages.empty());
	REQUIRE(binding_count(Fixture) == 1);
	REQUIRE(card_count(Fixture, sDocumentId) == 1);

	// 소유 창이 없으면 마지막 창에서 연다(원본 _window_for_request).
	send_message(Fixture.Window(1).m_hWnd, WM_CLOSE, 0, 0);
	C_APP_FIXTURE::Pump();
	REQUIRE(Fixture.WindowCount() == 2);
	REQUIRE(open_path(Fixture, Path));
	REQUIRE(Fixture.WindowCount() == 2);
	C_MAIN& Last = Fixture.Window(1);
	REQUIRE(Last.DocumentId() == sDocumentId);
	REQUIRE(card_in_editor(Last) == sCardId);
	REQUIRE(Fixture.Fronted.back() == Last.m_hWnd);
}

TEST_CASE("W3-FB-203 a missing path and a directory are reported without creating a window",
	"[W3-file-binding][FS-port]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();

	REQUIRE_FALSE(open_path(Fixture, Fixture.Root() / L"없는파일.txt"));
	REQUIRE(Fixture.WindowCount() == 1);
	REQUIRE(Fixture.Messages.size() == 1);
	REQUIRE(Fixture.Messages.front().sTitle == L"파일 열기");
	REQUIRE(Fixture.Messages.front().sText == L"없는파일.txt: 파일을 찾을 수 없습니다.");
	REQUIRE(Fixture.Messages.front().hParent == Fixture.Window(0).m_hWnd);

	const auto Directory = Fixture.Root() / L"폴더";
	std::error_code Error;
	REQUIRE(fs::create_directory(Directory, Error));
	REQUIRE_FALSE(open_path(Fixture, Directory));
	REQUIRE(Fixture.WindowCount() == 1);
	REQUIRE(Fixture.Messages.size() == 2);
	REQUIRE(Fixture.Messages.back().sText == L"폴더: 디렉터리는 열 수 없습니다.");
	REQUIRE(binding_count(Fixture) == 0);
}

TEST_CASE("W3-FB-204 an unbindable file only shows the notice and creates no window",
	"[W3-file-binding][FS-port][WTL-CAP-FB-016]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	// 제어 문자가 있으면 결속 불가다(원본 has_control_chars).
	const std::string sBytes("\xEB\xB3\xB8\xEB\xAC\xB8\x01\xEB\x81\x9D", 10);
	const auto Path = write_bytes(Fixture, L"제어.txt", sBytes);
	HWND hBoxRoot = nullptr;
	HWND hOpening = nullptr;
	Fixture.OnAskCopyImport = [&](HWND _hOwner)
	{
		hBoxRoot = ::GetAncestor(_hOwner, GA_ROOT);
		hOpening = Fixture.Window(1).m_hWnd;
	};

	// 사본 가져오기를 물리면 열기는 실패하고 이 요청이 만든 창을 회수한다(원본 app.py:675~680).
	REQUIRE_FALSE(open_path(Fixture, Path));

	REQUIRE(Fixture.nCopyAsks == 1);
	// 상자의 소유 창은 이 요청이 만든 새 창이다.
	REQUIRE(hBoxRoot != nullptr);
	REQUIRE(hBoxRoot == hOpening);
	REQUIRE(Fixture.WindowCount() == 1);
	REQUIRE(binding_count(Fixture) == 0);
	REQUIRE(Fixture.Messages.empty());
	REQUIRE(read_bytes(Path) == sBytes);

	// 승낙하면 결속 없는 카드 사본이 새 창에 열린다(원본 document_page.py:788~800).
	Fixture.bCopyImport = true;
	REQUIRE(open_path(Fixture, Path));
	REQUIRE(Fixture.WindowCount() == 2);
	static_cast<void>(card_in_editor(Fixture.Window(1)));
	REQUIRE(card_count(Fixture, *Fixture.Window(1).DocumentId()) == 1);
	REQUIRE(binding_count(Fixture) == 0);
	REQUIRE(read_bytes(Path) == sBytes);
}

TEST_CASE("W3-FB-205 a file over the import ceiling is refused instead of silently truncated",
	"[W3-file-binding][FS-port]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	// 상한 + 1 로 읽지 않으면 이 파일이 앞 4 MiB 만 결속된 채 통과한다(감사 A-2).
	const auto Path = write_bytes(Fixture, L"과대.txt", std::string(app::MAX_IMPORT_FILE_BYTES + 1, 'a'));

	REQUIRE_FALSE(open_path(Fixture, Path));

	REQUIRE(Fixture.WindowCount() == 1);
	REQUIRE(binding_count(Fixture) == 0);
	REQUIRE(Fixture.Messages.size() == 1);
	REQUIRE(Fixture.Messages.front().sTitle == L"파일 열기 실패");
	REQUIRE(Fixture.Messages.front().sText == L"과대.txt: 파일당 4 MiB 상한을 초과했습니다.");
}

TEST_CASE("W3-FB-206 the held-path check runs before the zero-paragraph refusal",
	"[W3-file-binding][FS-port]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	const std::string sBytes = "   \n\n \n";
	const auto Path = write_bytes(Fixture, L"빈문단.txt", sBytes);
	std::string sPath;
	std::string sPathKey;
	REQUIRE(pynote::platform::ResolveBindingPath(utf8_path(Path), &sPath, &sPathKey));

	// 휴지통 카드가 그 경로를 쥐고 있게 만든다 - PrepareBindingPath 만 이 행을 지운다.
	auto& Repositories = Fixture.App().Repositories();
	const std::string sStaleCard = Fixture.CreateCard(Fixture.CreateDocument(u8"다른"_s, 1), u8"본문"_s);
	domain::S_FILE_BINDING Stale;
	Stale.sCardId = sStaleCard;
	Stale.sPath = sPath;
	Stale.sPathKey = sPathKey;
	Stale.sEncoding = "utf-8";
	Stale.eNewline = domain::E_NEWLINE_KIND::Lf;
	Stale.nBoundAtUs = 1;
	REQUIRE(Repositories.UpsertFileBinding(Stale) == storage::E_REPO_RESULT::Ok);
	const domain::S_CARD Card = Fixture.Card(sStaleCard);
	REQUIRE(Card.sCurrentRevisionId.has_value());
	REQUIRE(Repositories.UpdateCardDeletedState(sStaleCard, Card.nPositionKey, 12345,
		*Card.sCurrentRevisionId) == storage::E_REPO_RESULT::Ok);
	REQUIRE(binding_count(Fixture) == 1);

	// 문단 0 파일은 빈 편집면 + 결속 대기로 열린다(원본 document_page.py:352~353·833~838).
	REQUIRE(open_path(Fixture, Path));

	// 점유 해소는 문단 0 갈래보다 먼저다.
	REQUIRE(binding_count(Fixture) == 0);
	REQUIRE(Fixture.WindowCount() == 2);
	C_MAIN& Window = Fixture.Window(1);
	REQUIRE_FALSE(Window.DocumentPage().HasSession());
	// 새 창이 휴지통 카드의 문서를 고를 수 있어 살아 있는 카드만 센다.
	std::vector<domain::S_CARD> Cards;
	REQUIRE(Repositories.ListCards(*Window.DocumentId(), &Cards) == storage::E_REPO_RESULT::Ok);
	for (const domain::S_CARD& Item : Cards) { REQUIRE(Item.nDeletedAtUs.has_value()); }
	REQUIRE(C_APP_FIXTURE::StatusText(Window).find(L"원본 공백 내용은 첫 저장 때 대체됩니다") != std::wstring::npos);
	REQUIRE(Fixture.Messages.empty());
	REQUIRE(Fixture.nCopyAsks == 0);
	REQUIRE(read_bytes(Path) == sBytes);
}

// 대응 원본: 없음. 기동 인자로 받은 빈 파일이 첫 저장까지 이어지는지 본다. pytest node ID 는 존재하지 않는다.
TEST_CASE("a blank file given at start-up opens an empty editor and the typed text is saved to it",
	"[W3-file-binding][FS-port]")
{
	C_APP_FIXTURE Fixture;
	const auto Path = write_bytes(Fixture, L"빈파일.txt", std::string{});

	Fixture.Start({ Path.native() });

	REQUIRE(Fixture.WindowCount() == 2);
	C_MAIN& Window = Fixture.Window(1);
	REQUIRE_FALSE(Window.DocumentPage().HasSession());
	REQUIRE(Fixture.Messages.empty());
	REQUIRE(read_bytes(Path).empty());

	C_APP_FIXTURE::Type(Window, L"첫 카드");
	C_APP_FIXTURE::Pump();
	REQUIRE(read_bytes(Path).empty());
	send_message(Window.m_hWnd, WM_COMMAND, MAKEWPARAM(IDM_SAVE_CARD, 0), 0);
	C_APP_FIXTURE::Pump();

	REQUIRE(read_bytes(Path) == u8"첫 카드"_s);
	REQUIRE(binding_count(Fixture) == 1);
}

// 대응 원본: 없음. 상자가 메시지를 돌리는 사이의 종료가 열던 창의 객체를 해제하지 않는지 보는
// Win32 수명 시험이다. pytest node ID 는 존재하지 않는다.
TEST_CASE("quitting while the copy-import question is up keeps the opening window until the open returns",
	"[W3-file-binding][FS-port]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	const std::string sBytes("a\x01" "b", 3);
	const auto Path = write_bytes(Fixture, L"제어.txt", sBytes);
	Fixture.bCopyImport = true;
	bool bStorageKept = false;
	Fixture.OnAskCopyImport = [&](HWND)
	{
		// 두 번째 실행이 만든 새 창은 상자에 막히지 않아 거기서 종료할 수 있다.
		Fixture.App().CreateMainWindow();
		Fixture.App().RequestApplicationQuit();
		C_APP_FIXTURE::Pump();
		// 창 객체의 은퇴와 마지막 창 뒤의 마무리(저장소 닫기)는 같은 자리에서 미뤄진다.
		bStorageKept = Fixture.App().Database().Handle() != nullptr;
	};

	REQUIRE_FALSE(open_path(Fixture, Path));

	REQUIRE(bStorageKept);
	// 열기가 돌아온 뒤에는 미룬 마무리가 돈다.
	REQUIRE(Fixture.App().Database().Handle() == nullptr);
	REQUIRE(C_APP_FIXTURE::NativeMainWindowCount() == 0);
	REQUIRE(read_bytes(Path) == sBytes);
	Fixture.Stop();
	Fixture.WithDatabase([](storage::C_DATABASE& _Database, storage::C_REPOSITORIES&)
	{
		sqlite3_stmt* pStatement = nullptr;
		REQUIRE(::sqlite3_prepare_v2(_Database.Handle(), "SELECT COUNT(*) FROM cards",
			-1, &pStatement, nullptr) == SQLITE_OK);
		REQUIRE(::sqlite3_step(pStatement) == SQLITE_ROW);
		CHECK(::sqlite3_column_int(pStatement, 0) == 0);
		::sqlite3_finalize(pStatement);
	});
}
