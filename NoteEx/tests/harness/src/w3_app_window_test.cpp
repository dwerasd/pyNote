#include <catch_amalgamated.hpp>

#include "pynote/harness/app_fixture.h"

#include "Resource.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/win32_harness.h"
#include "pynote/platform/win32_device_settings.h"
#include "pynote/platform/win32_file_system.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

// 앱 객체가 있어야 볼 수 있는 W1·W3 행이다. 창은 실물이고 바깥으로 나가는 자리(대화상자·
// 전경 창·레지스트리)만 픽스처의 대역이다.

namespace
{
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::send_message;
	using pynote::harness::literals::operator""_s;

	std::string utf8_path(const std::filesystem::path& _Path)
	{
		const std::u8string sPath = _Path.u8string();
		return(std::string(sPath.begin(), sPath.end()));
	}

	std::string hex(const std::string& _sBytes)
	{
		constexpr char DIGITS[] = "0123456789abcdef";
		std::string sResult;
		for (const char ch : _sBytes)
		{
			sResult.push_back(DIGITS[static_cast<unsigned char>(ch) >> 4]);
			sResult.push_back(DIGITS[static_cast<unsigned char>(ch) & 0x0f]);
		}
		return(sResult);
	}

	std::vector<std::filesystem::path> files_containing(
		const std::filesystem::path& _Directory, const std::wstring& _sPart)
	{
		std::vector<std::filesystem::path> Result;
		std::error_code Error;
		for (const auto& Entry : std::filesystem::directory_iterator(_Directory, Error))
		{
			const std::wstring sName = Entry.path().filename().native();
			if (sName.find(_sPart) != std::wstring::npos && sName.ends_with(L".sqlite3"))
			{
				Result.push_back(Entry.path());
			}
		}
		return(Result);
	}

	std::filesystem::path touch(const std::filesystem::path& _Path, const std::string& _sBytes)
	{
		std::ofstream Output(_Path, std::ios::binary | std::ios::trunc);
		Output << _sBytes;
		return(_Path);
	}

	void command(C_MAIN& _Window, int _nCommand)
	{
		send_message(_Window.m_hWnd, WM_COMMAND, MAKEWPARAM(_nCommand, 0), 0);
	}

	bool menu_checked(const C_MAIN& _Window, int _nCommand)
	{
		return((::GetMenuState(_Window.RuntimeMenu(), _nCommand, MF_BYCOMMAND) & MF_CHECKED) != 0);
	}

	// 제목의 줄표는 CP949 밖이라 기대값을 CHECK 안에 직접 쓰면 문자열화에서 경고가 난다.
	std::wstring window_title(HWND _hWindow)
	{
		wchar_t Title[128] = {};
		::GetWindowTextW(_hWindow, Title, static_cast<int>(std::size(Title)));
		return(Title);
	}

	// 게시된 메시지를 전달하며 비우다 WM_QUIT 을 만나면 참이다. 종료는 창의 은퇴 메시지가 처리돼야
	// 게시되므로 큐를 들여다보기만 해서는 보이지 않는다.
	bool pump_until_quit()
	{
		MSG Message{};
		for (int i = 0; i < 4096 && ::PeekMessageW(&Message, nullptr, 0, 0, PM_REMOVE); ++i)
		{
			if (Message.message == WM_QUIT) { return(true); }
			pynote::harness::dispatch_peeked_message(Message);
		}
		return(false);
	}

	// 창이 가진 문서의 유일한 카드에 걸린 결속 경로다.
	std::string bound_path(C_APP_FIXTURE& _Fixture, C_MAIN& _Window)
	{
		std::vector<domain::S_CARD> Cards;
		REQUIRE(_Fixture.App().Repositories().ListCards(*_Window.DocumentId(), &Cards) == storage::E_REPO_RESULT::Ok);
		REQUIRE(Cards.size() == 1);
		domain::S_FILE_BINDING Binding;
		REQUIRE(_Fixture.App().Repositories().GetFileBinding(Cards[0].sId, &Binding) == storage::E_REPO_RESULT::Ok);
		return(Binding.sPath);
	}
}

// 대응 원본: tests/ui/test_app_smoke.py::test_app_context_entrypoint_creates_pre_migration_backup
TEST_CASE("PLAN-W1-0024 application start takes one pre-migration backup into the configured folder", "[W3-app][PLAN-W1-0024][WTL-CAP-FI-008]")
{
	C_APP_FIXTURE Fixture;
	const auto Backups = Fixture.Root() / L"migration-backups";
	std::filesystem::create_directories(Fixture.Locations().Database.parent_path());
	{
		storage::C_DATABASE Legacy;
		REQUIRE(Legacy.Open(utf8_path(Fixture.Locations().Database)));
		REQUIRE(Legacy.Execute(
			u8"CREATE TABLE schema_version(id INTEGER PRIMARY KEY, version INTEGER NOT NULL, "
			u8"applied_at_us INTEGER NOT NULL)"_s));
		REQUIRE(Legacy.Execute(u8"INSERT INTO schema_version(id, version, applied_at_us) VALUES (1, 0, 0)"_s));
	}
	Fixture.SeedDeviceSettings("backup/location=s:" + hex(utf8_path(Backups)) + "\n");

	Fixture.Start();
	CHECK(files_containing(Backups, L".pre-migration-").size() == 1);
	CHECK(Fixture.App().Database().SchemaVersion() > 0);
	// 이미 최신인 DB 를 다시 열면 백업을 더 만들지 않는다.
	Fixture.Stop();
	Fixture.Start();
	CHECK(files_containing(Backups, L".pre-migration-").size() == 1);
}

// 대응 원본: tests/ui/test_app_smoke.py::test_periodic_backup_checks_integrity_first_and_reports_failure
TEST_CASE("PLAN-W1-0025 automatic maintenance checks integrity before backup and reports the failure", "[W3-app][PLAN-W1-0025]")
{
	C_APP_FIXTURE Fixture;
	const auto Backups = Fixture.Locations().Database.parent_path() / L"backups";

	SECTION("a healthy database is backed up and the timer stays active")
	{
		Fixture.Start();
		CHECK(Fixture.App().MaintenanceTimerActive());
		CHECK(files_containing(Backups, L".auto-").size() == 1);
		CHECK(Fixture.Messages.empty());
	}
	SECTION("a failed quick check skips the backup until the database is healthy again")
	{
		// CHECK 제약을 어긴 행은 PRAGMA quick_check 가 잡는다.
		Fixture.Execute(u8"CREATE TABLE injected_probe(value INTEGER CHECK (value > 0))"_s);
		Fixture.WithDatabase([](storage::C_DATABASE& _Database, storage::C_REPOSITORIES&)
		{
			REQUIRE(_Database.Execute(u8"PRAGMA ignore_check_constraints = ON"_s));
			REQUIRE(_Database.Execute(u8"INSERT INTO injected_probe(value) VALUES (-1)"_s));
		});
		pynote::harness::C_DEBUG_OUTPUT_CAPTURE Log;
		Fixture.Start();

		CHECK(Fixture.App().MaintenanceTimerActive());
		// 백업 단계에 들어갔다면 대상 폴더부터 만든다.
		CHECK_FALSE(std::filesystem::exists(Backups));
		REQUIRE(Fixture.Messages.size() == 1);
		CHECK(Fixture.Messages[0].sTitle == L"자동 백업 실패");
		CHECK(Fixture.Messages[0].nIcon == MB_ICONERROR);
		CHECK(Fixture.Messages[0].hParent == Fixture.Window(0).m_hWnd);
		CHECK(Fixture.Messages[0].sText == L"자동 백업 전 DB 무결성 검사 또는 백업에 실패했습니다: "
			L"SQLite 무결성 검사에 실패했습니다: CHECK constraint failed in injected_probe");
		CHECK(Log.Contains(Fixture.Messages[0].sText));

		// 타이머가 같은 순서를 다시 돈다 - 아직 고장이면 다시 알리고 백업은 없다.
		REQUIRE(C_APP_FIXTURE::Dispatcher() != nullptr);
		send_message(C_APP_FIXTURE::Dispatcher(), WM_TIMER, 1, 0);
		CHECK(Fixture.Messages.size() == 2);
		CHECK_FALSE(std::filesystem::exists(Backups));

		Fixture.Execute(u8"DELETE FROM injected_probe"_s);
		send_message(C_APP_FIXTURE::Dispatcher(), WM_TIMER, 1, 0);
		CHECK(Fixture.Messages.size() == 2);
		CHECK(files_containing(Backups, L".auto-").size() == 1);
	}
}

// 대응 원본: tests/ui/test_app_smoke.py::test_root_launcher_starts_in_offscreen_smoke_mode
// 원본은 런처를 프로세스로 띄워 종료 코드를 본다. 여기는 시험 프로세스 안의 앱 객체라
// NoteEx.exe 의 종료 코드·wWinMain·명령줄 해석은 보지 않는다.
TEST_CASE("PLAN-W3-0001 the application starts runs its message loop and exits with code zero", "[W3-app][PLAN-W3-0001]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	REQUIRE(Fixture.WindowCount() == 1);
	CHECK(::IsWindowVisible(Fixture.Window(0).m_hWnd) != FALSE);
	::PostMessageW(Fixture.Window(0).m_hWnd, WM_COMMAND, MAKEWPARAM(IDM_EXIT, 0), 0);
	CHECK(Fixture.Run() == 0);
	CHECK(C_APP_FIXTURE::NativeMainWindowCount() == 0);
	CHECK_FALSE(Fixture.App().MaintenanceTimerActive());
	CHECK(std::filesystem::exists(Fixture.Locations().Database));
	CHECK(Fixture.Messages.empty());
}

// 대응 원본: tests/ui/test_app_smoke.py::test_application_quit_is_cancelled_before_about_to_quit_for_dirty_window
TEST_CASE("PLAN-W3-0006 application quit is cancelled while a dirty window cannot be saved", "[W3-app][PLAN-W3-0006]")
{
	C_APP_FIXTURE Fixture;
	const std::string sSecondDocument = Fixture.CreateDocument(u8"둘째 문서"_s, 1);
	const std::string sFirstDocument = Fixture.CreateDocument(u8"종료 문서"_s, 2);
	// 카드 생성이 문서 수정 시각을 올리므로 먼저 열릴 문서의 카드를 나중에 만든다.
	const std::string sSecondCard = Fixture.CreateCard(sSecondDocument, u8"둘째 본문"_s);
	const std::string sFirstCard = Fixture.CreateCard(sFirstDocument, u8"확정 본문"_s);
	Fixture.Start();
	REQUIRE(Fixture.App().CreateMainWindow());
	C_MAIN& First = Fixture.Window(0);
	C_MAIN& Second = Fixture.Window(1);
	REQUIRE(*First.DocumentId() == sFirstDocument);
	REQUIRE(*Second.DocumentId() == sSecondDocument);
	REQUIRE(First.OpenCard(sFirstCard));
	Fixture.Type(First, L"앱 종료 직전 미저장 본문");
	REQUIRE(Fixture.Drafts(sFirstDocument).empty());
	const auto edit_second = [&]()
	{
		REQUIRE(Second.OpenCard(sSecondCard));
		Fixture.Type(Second, L"둘째 창 미저장 본문");
		REQUIRE(Fixture.Drafts(sSecondDocument).empty());
	};
	Fixture.Execute(
		u8"CREATE TRIGGER deny_save BEFORE UPDATE OF body ON cards BEGIN SELECT RAISE(ABORT, 'deny'); END"_s);

	SECTION("keep editing")
	{
		edit_second();
		Fixture.LeaveChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Cancel;
		command(Second, IDM_EXIT);

		CHECK(Fixture.nLeaveAsks == 1);
		CHECK_FALSE(pump_until_quit());
		Fixture.Pump();
		REQUIRE(Fixture.WindowCount() == 2);
		CHECK(First.DocumentPage().HasDirtySession());
		// 승인을 묻기 전에 모든 창의 초안을 보호했다.
		const auto FirstDrafts = Fixture.Drafts(sFirstDocument);
		REQUIRE(FirstDrafts.size() == 1);
		CHECK(FirstDrafts[0].sDraftText.find(u8"앱 종료 직전 미저장 본문"_s) != std::string::npos);
		CHECK(Fixture.Drafts(sSecondDocument).size() == 1);
		CHECK(Fixture.Card(sFirstCard).sBody == u8"확정 본문"_s);
		// 거부한 뒤에도 새 창을 만들 수 있다.
		CHECK(Fixture.App().CreateMainWindow());
	}
	SECTION("a window whose draft cannot be protected still leaves the other drafts protected")
	{
		Fixture.Execute(u8"CREATE TRIGGER deny_draft BEFORE INSERT ON drafts WHEN NEW.document_id = '"_s +
			sFirstDocument + u8"' BEGIN SELECT RAISE(ABORT, 'deny'); END"_s);
		// 둘째 창으로 옮길 때 도는 첫 창의 조용한 보호도 이 실패를 만난다.
		edit_second();
		REQUIRE(Fixture.Messages.empty());
		command(Second, IDM_EXIT);
		CHECK(Fixture.nLeaveAsks == 0);
		// 보호에 실패한 창 하나만 원본 문구로 알린다(protect_open_pages).
		REQUIRE(Fixture.Messages.size() == 1);
		CHECK(Fixture.Messages[0].hParent == First.m_hWnd);
		CHECK(Fixture.Messages[0].sTitle == L"초안 보호 실패");
		CHECK(Fixture.Messages[0].sText ==
			L"종료 전 recovery draft를 보호하지 못했습니다. 편집 내용을 확인한 뒤 다시 시도하세요.");
		CHECK(Fixture.Messages[0].nIcon == MB_ICONERROR);
		CHECK_FALSE(pump_until_quit());
		CHECK(Fixture.WindowCount() == 2);
		CHECK(Fixture.Drafts(sFirstDocument).empty());
		CHECK(Fixture.Drafts(sSecondDocument).size() == 1);
	}
	Fixture.Execute(u8"DROP TRIGGER deny_save"_s);
}

// 대응 원본: tests/ui/test_app_smoke.py::test_application_quit_auto_saves_dirty_window_and_requests_qt_quit
TEST_CASE("PLAN-W3-0007 application quit saves a dirty window without asking and then quits", "[W3-app][PLAN-W3-0007]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocument = Fixture.CreateDocument(u8"자동저장 종료 문서"_s, 1);
	const std::string sCard = Fixture.CreateCard(sDocument, u8"종료 전 확정 본문"_s);
	Fixture.Start();
	REQUIRE(Fixture.Window(0).OpenCard(sCard));
	Fixture.Type(Fixture.Window(0), L"앱 종료에서 자동 저장할 본문");
	const std::size_t nRevisions = Fixture.RevisionCount(sCard);

	command(Fixture.Window(0), IDM_EXIT);

	CHECK(Fixture.nLeaveAsks == 0);
	// 창은 이미 파괴됐고 저장소는 은퇴 메시지를 처리할 때 닫힌다.
	const auto Stored = Fixture.Card(sCard);
	CHECK(Stored.sBody.find(u8"앱 종료에서 자동 저장할 본문"_s) != std::string::npos);
	CHECK_FALSE(Stored.nDeletedAtUs.has_value());
	CHECK(Fixture.RevisionCount(sCard) == nRevisions + 1);
	std::vector<domain::S_EDIT_EVENT> Events;
	REQUIRE(Fixture.App().Repositories().ListEvents(sDocument, &Events) == storage::E_REPO_RESULT::Ok);
	CHECK(std::none_of(Events.begin(), Events.end(), [](const auto& _Event)
		{ return(_Event.eEventType == domain::E_EVENT_TYPE::Delete); }));
	CHECK(Fixture.Run() == 0);
	CHECK(C_APP_FIXTURE::NativeMainWindowCount() == 0);
}

// 대응 원본: tests/ui/test_card_multi_selection.py::test_new_window_starts_from_the_persisted_option
TEST_CASE("PLAN-W3-0011 a new window starts from the persisted multi selection option", "[W3-app][PLAN-W3-0011]")
{
	C_APP_FIXTURE Fixture;
	SECTION("enabled")
	{
		Fixture.SeedDeviceSettings("cards/multi_selection_enabled=b:1\n");
		Fixture.Start();
		REQUIRE(Fixture.App().CreateMainWindow());
		for (C_MAIN* pWindow : Fixture.App().Windows())
		{
			CHECK(menu_checked(*pWindow, IDM_MULTI_SELECTION));
			CHECK(pWindow->DocumentPage().MultiSelectionEnabled());
		}
	}
	SECTION("default is off")
	{
		Fixture.Start();
		CHECK_FALSE(menu_checked(Fixture.Window(0), IDM_MULTI_SELECTION));
		CHECK_FALSE(Fixture.Window(0).DocumentPage().MultiSelectionEnabled());
	}
}

// 대응 원본: tests/ui/test_card_multi_selection.py::test_the_option_survives_a_fresh_settings_instance
TEST_CASE("PLAN-W3-0014 the multi selection option survives a fresh settings instance", "[W3-app][PLAN-W3-0014]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	command(Fixture.Window(0), IDM_MULTI_SELECTION);
	REQUIRE(menu_checked(Fixture.Window(0), IDM_MULTI_SELECTION));
	{
		// 같은 객체를 다시 읽으면 메모리 값만 보인다 - 파일에서 새로 읽는다.
		pynote::platform::C_WIN32_FILE_SYSTEM FileSystem;
		pynote::platform::C_WIN32_DEVICE_SETTINGS Reopened(FileSystem, Fixture.Locations().sRegistryRoot);
		REQUIRE(Reopened.Initialize());
		REQUIRE(Reopened.IniPath() == Fixture.App().Settings().IniPath());
		bool bEnabled = false;
		REQUIRE(Reopened.GetBool("cards/multi_selection_enabled", &bEnabled));
		CHECK(bEnabled);
	}
	Fixture.Stop();
	Fixture.Start();
	CHECK(menu_checked(Fixture.Window(0), IDM_MULTI_SELECTION));
	CHECK(Fixture.Window(0).DocumentPage().MultiSelectionEnabled());
}

// 대응 원본: tests/ui/test_editor_split_and_last_tab.py::test_switching_document_replaces_page_and_keeps_window_open
TEST_CASE("PLAN-W3-0021 switching the document replaces the page and keeps the window open", "[W3-app][PLAN-W3-0021]")
{
	C_APP_FIXTURE Fixture;
	const std::string sSecond = Fixture.CreateDocument(u8"둘째 문서"_s, 1);
	const std::string sFirst = Fixture.CreateDocument(u8"첫 문서"_s, 2);
	const std::string sSecondCard = Fixture.CreateCard(sSecond, u8"둘째 카드"_s);
	const std::string sFirstCard = Fixture.CreateCard(sFirst, u8"첫 카드"_s);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(*Window.DocumentId() == sFirst);
	const HWND hWindow = Window.m_hWnd;
	REQUIRE(Window.OpenCard(sFirstCard));

	REQUIRE(Fixture.App().OpenDocument(Window.Token(), sSecond));

	CHECK(Fixture.WindowCount() == 1);
	CHECK(::IsWindow(hWindow) != FALSE);
	CHECK(::IsWindowVisible(hWindow) != FALSE);
	CHECK(*Window.DocumentId() == sSecond);
	const std::wstring sExpectedTitle = L"둘째 문서 — pyNote";
	CHECK(window_title(hWindow) == sExpectedTitle);
	CHECK(C_APP_FIXTURE::StatusText(Window) == L"1개 카드 · 5자 · 모든 변경 저장됨 · 로컬 DB");
	// 페이지가 바뀌었다 - 앞 문서의 편집 세션과 카드는 남지 않는다.
	CHECK_FALSE(Window.DocumentPage().HasSession());
	CHECK_FALSE(Window.OpenCard(sFirstCard));
	CHECK(Window.OpenCard(sSecondCard));
	// 창 구성이 새 문서로 저장되고 앞 문서는 다시 열 수 있다.
	domain::S_WORKSPACE_WINDOW Saved;
	REQUIRE(Fixture.App().Repositories().GetWorkspaceWindow(Window.WorkspaceId(), &Saved) == storage::E_REPO_RESULT::Ok);
	CHECK(Saved.OpenDocumentIds == std::vector<std::string>{ sSecond });
	REQUIRE(Fixture.App().OpenDocumentInNewWindow(sFirst));
	REQUIRE(Fixture.WindowCount() == 2);
	CHECK(*Fixture.Window(1).DocumentId() == sFirst);
	// 없는 문서로는 바꾸지 않는다.
	CHECK_FALSE(Fixture.App().OpenDocument(Window.Token(), "missing"));
	CHECK(*Window.DocumentId() == sSecond);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_document_list_state_publish_path_updates_active_status_bar
// 앱 쪽 절반이다. 문서 목록의 이름 바꾸기는 시험이 직접 한다(저장소 UpdateDocument + 발행).
TEST_CASE("PLAN-W3-0044 a rename published from the document list refreshes the active status bar (app half)", "[W3-app][PLAN-W3-0044]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocument = Fixture.CreateDocument(u8"상태 변경 전"_s, 1);
	Fixture.CreateCard(sDocument, u8"상태바 본문"_s);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	::SetWindowTextW(Window.StatusHwnd(), L"갱신 전 상태");

	auto Renamed = Fixture.Document(sDocument);
	Renamed.sTitle = u8"상태 변경 후"_s;
	REQUIRE(Fixture.App().Repositories().UpdateDocument(Renamed) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Fixture.App().PublishDocumentChange(sDocument));

	CHECK(C_APP_FIXTURE::StatusText(Window) == L"1개 카드 · 6자 · 모든 변경 저장됨 · 로컬 DB");
	const std::wstring sExpectedTitle = L"상태 변경 후 — pyNote";
	CHECK(window_title(Window.m_hWnd) == sExpectedTitle);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_purge_publish_path_updates_refilled_active_status_bar
// 앱 쪽 절반이다. 휴지통 이동·영구 삭제·발행은 시험이 직접 한다.
TEST_CASE("PLAN-W3-0046 a purge refills the window and refreshes its status bar (app half)", "[W3-app][PLAN-W3-0046]")
{
	C_APP_FIXTURE Fixture;
	const std::string sFallback = Fixture.CreateDocument(u8"purge 대체"_s, 1);
	Fixture.CreateCard(sFallback, u8"대체 문서 상태바 본문"_s);
	// 카드 생성이 대체 문서의 수정 시각을 올리므로 대상은 그보다 뒤(2100년)로 둔다.
	const std::string sTarget = Fixture.CreateDocument(u8"purge 대상"_s, 4102444800000000);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(*Window.DocumentId() == sTarget);
	auto Trashed = Fixture.Document(sTarget);
	Trashed.nTrashedAtUs = 1;
	REQUIRE(Fixture.App().Repositories().UpdateDocument(Trashed) == storage::E_REPO_RESULT::Ok);
	::SetWindowTextW(Window.StatusHwnd(), L"갱신 전 상태");

	REQUIRE(Fixture.App().DestructivePreflight(sTarget));
	Fixture.PurgeDocument(sTarget);
	REQUIRE(Fixture.App().PublishDocumentChange(sTarget));

	CHECK(Fixture.WindowCount() == 1);
	CHECK(*Window.DocumentId() == sFallback);
	CHECK(C_APP_FIXTURE::StatusText(Window) == L"1개 카드 · 12자 · 모든 변경 저장됨 · 로컬 DB");
}

// 대응 원본: tests/ui/test_file_open_launch.py::test_bound_path_routes_to_the_owning_window_across_windows
TEST_CASE("PLAN-W3-9001 a bound path routes to the owning window across windows", "[W3-app][PLAN-W3-9001]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	const auto Path = touch(Fixture.Root() / L"교차.txt", u8"본문\n"_s);
	REQUIRE(Fixture.App().OpenPath(Path.native()));
	REQUIRE(Fixture.WindowCount() == 2);
	C_MAIN& Owner = Fixture.Window(1);
	const std::string sOwnerDocument = *Owner.DocumentId();
	REQUIRE(Fixture.App().CreateMainWindow());
	const std::size_t nWindows = Fixture.WindowCount();
	Fixture.Fronted.clear();

	REQUIRE(Fixture.App().OpenPath(Path.native()));

	CHECK(Fixture.WindowCount() == nWindows);
	CHECK(*Owner.DocumentId() == sOwnerDocument);
	CHECK(*Fixture.Window(2).DocumentId() != sOwnerDocument);
	CHECK_FALSE(Fixture.Fronted.empty());
	CHECK(std::all_of(Fixture.Fronted.begin(), Fixture.Fronted.end(),
		[&](HWND _hWindow) { return(_hWindow == Owner.m_hWnd); }));
	// 결속 카드가 편집기까지 열린다.
	CHECK(Owner.DocumentPage().HasSession());
	CHECK_FALSE(Fixture.Window(2).DocumentPage().HasSession());

	// 결속 문서를 연 창이 없으면 새 창을 만들지 않고 마지막 창에서 연다.
	Fixture.App().RequestCloseWindow(Owner.Token());
	Fixture.Pump();
	REQUIRE(Fixture.WindowCount() == nWindows - 1);
	REQUIRE(Fixture.App().OpenPath(Path.native()));
	CHECK(Fixture.WindowCount() == nWindows - 1);
	CHECK(*Fixture.Window(1).DocumentId() == sOwnerDocument);
	CHECK(Fixture.Window(1).DocumentPage().HasSession());
	CHECK(Fixture.Fronted.back() == Fixture.Window(1).m_hWnd);
}

// 대응 원본: tests/ui/test_file_open_launch.py::test_first_run_opens_each_path_in_a_new_window_and_activates_the_last
TEST_CASE("PLAN-W3-9002 the first run opens each path in a new window and activates the last", "[W3-app][PLAN-W3-9002]")
{
	C_APP_FIXTURE Fixture;
	const auto First = touch(Fixture.Root() / L"첫.txt", u8"첫 본문\n"_s);
	const auto Second = touch(Fixture.Root() / L"둘째.txt", u8"둘째 본문\n"_s);

	Fixture.Start({ First.native(), Second.native() });

	// 복원한 창 하나에 경로마다 창 하나가 더해진다.
	REQUIRE(Fixture.WindowCount() == 3);
	C_MAIN& FirstWindow = Fixture.Window(1);
	C_MAIN& SecondWindow = Fixture.Window(2);
	CHECK(bound_path(Fixture, FirstWindow) == utf8_path(std::filesystem::canonical(First)));
	CHECK(bound_path(Fixture, SecondWindow) == utf8_path(std::filesystem::canonical(Second)));
	CHECK(FirstWindow.DocumentPage().HasSession());
	CHECK(SecondWindow.DocumentPage().HasSession());
	CHECK_FALSE(Fixture.Window(0).DocumentPage().HasSession());
	CHECK(Fixture.Fronted == std::vector<HWND>{ FirstWindow.m_hWnd, SecondWindow.m_hWnd });
	CHECK(Fixture.Messages.empty());
}

// 대응 원본: tests/ui/test_file_open_launch.py::test_rejected_file_argument_reclaims_the_window_it_created
// 첫 갈래는 사본 가져오기를 물린 이진 파일이고 둘째는 창을 만든 뒤의 실패다. 둘 다 만든 창을
// 회수한다.
TEST_CASE("PLAN-W3-9004 a rejected file argument reclaims the window it created", "[W3-app][PLAN-W3-9004]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	const std::size_t nWindows = Fixture.WindowCount();

	SECTION("unbindable bytes are refused")
	{
		const auto Binary = touch(Fixture.Root() / L"그림.png",
			std::string("\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR", 16));
		CHECK_FALSE(Fixture.App().OpenPath(Binary.native()));
		CHECK(Fixture.nCopyAsks == 1);
		CHECK(Fixture.Messages.empty());
	}
	SECTION("a failure after the window was created")
	{
		const auto Text = touch(Fixture.Root() / L"본문.txt", u8"본문\n"_s);
		Fixture.Execute(u8"CREATE TRIGGER deny_binding BEFORE INSERT ON card_file_bindings "
			u8"BEGIN SELECT RAISE(ABORT, 'deny'); END"_s);
		CHECK_FALSE(Fixture.App().OpenPath(Text.native()));
	}
	Fixture.Pump();
	CHECK(Fixture.WindowCount() == nWindows);
	CHECK(C_APP_FIXTURE::NativeMainWindowCount() == nWindows);
	std::vector<domain::S_WORKSPACE_WINDOW> Records;
	REQUIRE(Fixture.App().Repositories().ListWorkspaceWindows(&Records) == storage::E_REPO_RESULT::Ok);
	CHECK(Records.size() == nWindows);
}
