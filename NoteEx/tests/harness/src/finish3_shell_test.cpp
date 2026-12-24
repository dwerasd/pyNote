#include <catch_amalgamated.hpp>

#include "pynote/harness/app_fixture.h"

#include "CSettingsDialog.h"
#include "CTextEditor.h"
#include "CWindowLayout.h"
#include "Resource.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/win32_harness.h"
#include "pynote/platform/win32_device_settings.h"
#include "pynote/platform/win32_single_instance.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

// 앱 객체를 거쳐야만 보이는 창 수명·설정 결선의 남은 절반을 본다. 창은 실물이고 바깥으로
// 나가는 자리만 픽스처의 대역이다.

namespace
{
	namespace domain = pynote::core::domain;
	namespace shell = pynote::shell;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::send_message;
	using pynote::harness::literals::operator""_s;
	using E_CONTROL = pynote::shell::E_SETTINGS_CONTROL;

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

	std::wstring window_text(HWND _hWindow)
	{
		wchar_t Text[64] = {};
		::GetWindowTextW(_hWindow, Text, static_cast<int>(std::size(Text)));
		return(Text);
	}

	// 앱의 장치 설정 INI 를 파일에서 읽는다. 앱이 내려간 뒤에는 LOCALAPPDATA 가 원래대로라
	// 설정 객체를 새로 만들면 사용자의 자리를 가리킨다.
	bool ini_contains(C_APP_FIXTURE& _Fixture, const std::string& _sKey)
	{
		std::ifstream Input(
			_Fixture.Locations().LocalAppData / L"pyNote" / L"pyNote" / L"NoteEx.ini", std::ios::binary);
		REQUIRE(Input.is_open());
		const std::string sBytes{ std::istreambuf_iterator<char>(Input), std::istreambuf_iterator<char>() };
		return(sBytes.find(_sKey + "=") != std::string::npos);
	}

	// 연결된 깨끗한 빈 카드를 만든다(원본 _save_empty_connected_card).
	std::string open_empty_card(C_APP_FIXTURE& _Fixture, C_MAIN& _Window)
	{
		const std::string sCardId = _Fixture.CreateCard(*_Window.DocumentId(), u8"비울 확정 본문"_s);
		REQUIRE(_Window.DocumentPage().Refresh());
		REQUIRE(_Window.OpenCard(sCardId));
		const HWND hEditor = _Window.DocumentPage().EditorHwnd();
		send_message(hEditor, EM_SETSEL, 0, -1);
		send_message(hEditor, WM_CLEAR, 0, 0);
		REQUIRE(_Window.DocumentPage().Save());
		REQUIRE(_Fixture.Card(sCardId).sBody.empty());
		return(sCardId);
	}
}

// 대응 원본: 없음. 원본 _activate_window(app.py:1082~1089)는 시험에서 대역으로 바뀌어 직접 보는 pytest 가 없다.
// showNormal 이 최대화까지 푸는 것은 probes/finish3_shell_activate.py 로 확인했다. pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-FI-006 activation brings a minimized window back to its normal size even if it was maximized", "[finish3-shell][WTL-CAP-FI-006]")
{
	const S_APPLICATION_SERVICES Services = ProductionServices();
	pynote::harness::TestWindow Window(pynote::harness::TestWindowOptions{ L"활성화 대상", 320, 200, true });
	// 화면에 최대화를 띄우지 않고 "최대화했다가 최소화한 창"을 만든다.
	WINDOWPLACEMENT Placement{};
	Placement.length = sizeof(Placement);
	REQUIRE(::GetWindowPlacement(Window.hwnd(), &Placement));
	Placement.flags = WPF_RESTORETOMAXIMIZED;
	Placement.showCmd = SW_SHOWMINNOACTIVE;
	REQUIRE(::SetWindowPlacement(Window.hwnd(), &Placement));
	REQUIRE(::IsIconic(Window.hwnd()));

	Services.BringToFront(Window.hwnd());

	CHECK_FALSE(::IsIconic(Window.hwnd()));
	CHECK_FALSE(::IsZoomed(Window.hwnd()));
	CHECK(::IsWindowVisible(Window.hwnd()));
}

// 대응 원본: 없음. 원본 run_automatic_maintenance(app.py:477~487)는 백업 실패도 같은 상자로 알리는데 그
// 갈래를 앱에서 보는 pytest 가 없다. 검사 실패 갈래는 PLAN-W1-0025 가 본다. pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-FI-010 a failed automatic backup shows the critical box and the application keeps running", "[finish3-shell][WTL-CAP-FI-010]")
{
	C_APP_FIXTURE Fixture;
	// 최신 스키마를 먼저 만들어 마이그레이션 백업이 돌지 않게 한다.
	Fixture.WithDatabase([](storage::C_DATABASE&, storage::C_REPOSITORIES&) {});
	{
		// 백업 폴더 자리에 파일을 두면 폴더를 만들지 못한다.
		std::ofstream Block(Fixture.Locations().Database.parent_path() / L"backups", std::ios::binary);
		REQUIRE(Block.is_open());
	}

	Fixture.Start();

	REQUIRE(Fixture.Messages.size() == 1);
	CHECK(Fixture.Messages[0].sTitle == L"자동 백업 실패");
	CHECK(Fixture.Messages[0].nIcon == MB_ICONERROR);
	CHECK(Fixture.Messages[0].hParent == Fixture.Window(0).m_hWnd);
	CHECK(Fixture.Messages[0].sText.starts_with(L"자동 백업 전 DB 무결성 검사 또는 백업에 실패했습니다: "));
	CHECK(Fixture.App().MaintenanceTimerActive());
	CHECK(Fixture.WindowCount() == 1);
}

// 대응 원본: 없음. 원본 apply_settings(document_page.py:584~590)의 글꼴 적용을 저장값에서 편집기까지 잇는
// pytest 가 없다. pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-FI-109 the stored editor font reaches the editor at start and after the settings dialog saves", "[finish3-shell][WTL-CAP-FI-109]")
{
	C_APP_FIXTURE Fixture;
	Fixture.SeedDeviceSettings("editor/font_family=s:" + hex("Consolas") + "\n");
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	CHECK(Window.DocumentPage().Editor().FontFamily() == L"Consolas");

	bool bApplied = false;
	Fixture.OnRunSettings = [&bApplied](C_SETTINGS_DIALOG& _Dialog, HINSTANCE _hInstance, HWND _hOwner)
	{
		if (!_Dialog.Open(_hInstance, _hOwner)) { return; }
		::SetWindowTextW(_Dialog.Control(E_CONTROL::FontFamily), L"Arial");
		bApplied = _Dialog.Apply();
	};
	send_message(Window.m_hWnd, WM_COMMAND, IDM_SETTINGS, 0);

	REQUIRE(bApplied);
	CHECK(Window.DocumentPage().Editor().FontFamily() == L"Arial");
}

// 대응 원본: 없음. 원본 QDoubleSpinBox 의 범위(settings_dialog.py:63~65)와 set_idle_ms 결선
// (document_page.py:579~581)을 앱에서 보는 pytest 가 없다. pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-FI-112 the stored draft protection delay reaches draft protection and the field keeps 0.1 to 60 seconds", "[finish3-shell][WTL-CAP-FI-112]")
{
	using namespace std::chrono_literals;
	C_APP_FIXTURE Fixture;
	const std::string sDocument = Fixture.CreateDocument(u8"초안 문서"_s, 1);
	const std::string sCard = Fixture.CreateCard(sDocument, u8"확정 본문"_s);
	const auto set_idle = [&Fixture](const std::string& _sMs)
	{
		Fixture.WithDatabase([&_sMs](storage::C_DATABASE& _Database, storage::C_REPOSITORIES&)
		{
			REQUIRE(_Database.Execute("UPDATE data_policy_settings SET draft_idle_ms = " + _sMs + " WHERE id = 1"));
		});
	};
	// 기본 지연 2000ms 보다 짧은 창 안에 초안이 써져야 저장값이 닿은 것이다.
	const auto typed_draft_appears = [&](C_MAIN& _Window)
	{
		C_APP_FIXTURE::Type(_Window, L"더 친 글");
		REQUIRE(Fixture.Drafts(sDocument).empty());
		return(pynote::harness::wait_until(
			[&]() { return(!Fixture.Drafts(sDocument).empty()); }, 1500ms));
	};

	SECTION("a value stored before start-up")
	{
		set_idle("100");
		Fixture.Start();
		REQUIRE(Fixture.Window(0).OpenCard(sCard));
		CHECK(typed_draft_appears(Fixture.Window(0)));
	}
	SECTION("a value saved from the settings dialog")
	{
		Fixture.Start();
		C_MAIN& Window = Fixture.Window(0);
		REQUIRE(Window.OpenCard(sCard));
		bool bApplied = false;
		Fixture.OnRunSettings = [&bApplied](C_SETTINGS_DIALOG& _Dialog, HINSTANCE _hInstance, HWND _hOwner)
		{
			if (!_Dialog.Open(_hInstance, _hOwner)) { return; }
			::SetWindowTextW(_Dialog.Control(E_CONTROL::DraftIdleSeconds), L"0.1");
			bApplied = _Dialog.Apply();
		};
		send_message(Window.m_hWnd, WM_COMMAND, IDM_SETTINGS, 0);
		REQUIRE(bApplied);
		CHECK(typed_draft_appears(Window));
	}
	SECTION("the field limits")
	{
		std::wstring sShown;
		std::wstring sStepped;
		const auto run_dialog = [&](const std::string& _sStoredMs, WPARAM _nKey)
		{
			Fixture.Stop();
			set_idle(_sStoredMs);
			Fixture.Start();
			sShown.clear();
			sStepped.clear();
			Fixture.OnRunSettings = [&](C_SETTINGS_DIALOG& _Dialog, HINSTANCE _hInstance, HWND _hOwner)
			{
				if (!_Dialog.Open(_hInstance, _hOwner)) { return; }
				const HWND hField = _Dialog.Control(E_CONTROL::DraftIdleSeconds);
				sShown = window_text(hField);
				::SendMessageW(hField, WM_KEYDOWN, _nKey, 1);
				sStepped = window_text(hField);
			};
			send_message(Fixture.Window(0).m_hWnd, WM_COMMAND, IDM_SETTINGS, 0);
		};

		run_dialog("90000", VK_UP);
		CHECK(sShown == L"60.00");
		CHECK(sStepped == L"60.00");
		run_dialog("10", VK_DOWN);
		CHECK(sShown == L"0.10");
		CHECK(sStepped == L"0.10");
	}
}

// 대응 원본: tests/ui/test_multiwindow.py::test_non_last_close_removes_restore_row_and_full_quit_restores_rest
// 행의 삭제·보존은 스모크도 본다. 여기서는 창별 geometry 키가 함께 지워지고 남는 것까지 본다.
TEST_CASE("WTL-CAP-PL-024 closing a non-last window removes its row and geometry and the last window keeps both", "[finish3-shell][WTL-CAP-PL-024]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	REQUIRE(Fixture.App().CreateMainWindow());
	const std::string sKeptWindow = Fixture.Window(0).WorkspaceId();
	const std::string sClosedWindow = Fixture.Window(1).WorkspaceId();
	const std::string sKeptKey = shell::WindowGeometryKey(sKeptWindow);
	const std::string sClosedKey = shell::WindowGeometryKey(sClosedWindow);
	REQUIRE(Fixture.Window(0).PersistState());
	REQUIRE(Fixture.Window(1).PersistState());
	REQUIRE(Fixture.App().Settings().Sync());
	REQUIRE(ini_contains(Fixture, sClosedKey));

	Fixture.App().RequestCloseWindow(Fixture.Window(1).Token());
	Fixture.Pump();
	REQUIRE(Fixture.WindowCount() == 1);
	CHECK_FALSE(ini_contains(Fixture, sClosedKey));

	Fixture.App().RequestCloseWindow(Fixture.Window(0).Token());
	Fixture.Stop();
	CHECK(ini_contains(Fixture, sKeptKey));
	Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
	{
		std::vector<domain::S_WORKSPACE_WINDOW> Rows;
		REQUIRE(_Repositories.ListWorkspaceWindows(&Rows) == storage::E_REPO_RESULT::Ok);
		REQUIRE(Rows.size() == 1);
		CHECK(Rows[0].sWindowId == sKeptWindow);
	});
}

// 대응 원본: tests/ui/test_multiwindow.py::test_app_quit_continues_after_window_cleanup_entrypoint_raises
TEST_CASE("WTL-CAP-PL-025 a failing empty card cleanup does not stop the application quit or the later window", "[finish3-shell][WTL-CAP-PL-025]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	REQUIRE(Fixture.App().CreateMainWindow());
	const std::string sFirstCard = open_empty_card(Fixture, Fixture.Window(0));
	const std::string sSecondCard = open_empty_card(Fixture, Fixture.Window(1));
	Fixture.Window(0).DocumentPage().SetCleanupObserver([]() { throw std::runtime_error("injected"); });
	const pynote::harness::C_DEBUG_OUTPUT_CAPTURE Debug;

	Fixture.App().RequestApplicationQuit();

	CHECK(C_APP_FIXTURE::NativeMainWindowCount() == 0);
	CHECK_FALSE(Fixture.Card(sFirstCard).nDeletedAtUs);
	CHECK(Fixture.Card(sSecondCard).nDeletedAtUs);
	CHECK(Debug.Contains(L"빈 카드 정리 중 예외"));
}

// 대응 원본: 없음. 원본 main 의 finally(app.py:1236~1242)를 앱에서 보는 pytest 가 없다. pytest node ID 는
// 존재하지 않는다.
TEST_CASE("WTL-CAP-PL-026 closing the last window closes the database and releases the single instance", "[finish3-shell][WTL-CAP-PL-026]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	REQUIRE(Fixture.App().Database().IsOpen());

	::PostMessageW(Fixture.Window(0).m_hWnd, WM_CLOSE, 0, 0);
	REQUIRE(Fixture.Run() == 0);

	CHECK_FALSE(Fixture.App().Database().IsOpen());
	pynote::platform::C_WIN32_SINGLE_INSTANCE Next;
	CHECK(Next.Acquire(Fixture.Locations().Database.native()) ==
		pynote::platform::C_WIN32_SINGLE_INSTANCE::E_ACQUIRE_RESULT::Primary);
	Next.Close();
}
