#include <catch_amalgamated.hpp>

#include "CCardList.h"
#include "pynote/harness/app_fixture.h"

#include "Resource.h"
#include "pynote/core/application/workspace_state.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/win32_harness.h"
#include "pynote/platform/win32_device_settings.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// 사용자가 친 글자를 잃지 않는 계약이다 - 비활성화·유휴·세션 종료의 보호, 실패 통지, 창 닫기와
// 모달 상자, 기동 순서. 원본은 tests/ui/test_main_window_integration.py·test_card_editor.py 와
// src/pynote/app.py·main_window.py 다. 시간은 주입한 시계나 직접 보낸 WM_TIMER 로 만든다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::C_DEBUG_OUTPUT_CAPTURE;
	using pynote::harness::TestWindow;
	using pynote::harness::TestWindowOptions;
	using pynote::harness::send_message;
	using pynote::harness::wait_until;
	using pynote::harness::literals::operator""_s;
	using E_LEAVE = C_DOCUMENT_PAGE::E_LEAVE_CHOICE;

	// 파이프 스레드가 디스패처에 올리는 내부 번호다(CApplication.cpp 의 WM_NOTEEX_OPEN_FILE).
	constexpr UINT OPEN_FILE_MESSAGE = WM_APP + 22;
	const std::string TYPED_UTF8 = u8"미저장 본문"_s;
	constexpr wchar_t TYPED[] = L"미저장 본문";
	constexpr wchar_t EMPTY_STATUS[] = L"문서를 선택하거나 새 문서를 만드세요.";
	// 판정식에 긴 줄표를 직접 쓰면 Catch2 의 좁은 문자열화가 C4566 을 낸다.
	constexpr wchar_t WRITE_FAILED_PREFIX[] = L"저장 실패 — 다시 시도: ";

	struct S_SEED
	{
		std::string sDocumentId;
		std::string sCardId;
	};

	S_SEED seed_document(C_APP_FIXTURE& _Fixture, const std::string& _sTitle, std::int64_t _nUpdatedAtUs)
	{
		S_SEED Seed;
		Seed.sDocumentId = _Fixture.CreateDocument(_sTitle, _nUpdatedAtUs);
		Seed.sCardId = _Fixture.CreateCard(Seed.sDocumentId, u8"확정 본문"_s);
		return(Seed);
	}

	// 창 i 는 "window-<i>" 이고 자기 문서를 연다.
	std::vector<S_SEED> seed_windows(C_APP_FIXTURE& _Fixture, std::size_t _nCount)
	{
		std::vector<S_SEED> Seeds;
		for (std::size_t i = 0; i < _nCount; ++i)
		{
			Seeds.push_back(seed_document(_Fixture, u8"문서 "_s + std::to_string(i), 1));
		}
		_Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
		{
			for (std::size_t i = 0; i < Seeds.size(); ++i)
			{
				domain::S_WORKSPACE_WINDOW Saved;
				REQUIRE(_Repositories.SaveWorkspaceWindow("window-" + std::to_string(i),
					{ Seeds[i].sDocumentId }, Seeds[i].sDocumentId, &Saved) == storage::E_REPO_RESULT::Ok);
			}
		});
		return(Seeds);
	}

	// 픽스처의 격리 위치를 쓰되 서비스를 시험이 갈아 끼운다(픽스처의 services_ 는 private 이다).
	// 픽스처보다 뒤에 선언해 먼저 내려가게 한다.
	class C_HOOKED_APP final
	{
	public:
		explicit C_HOOKED_APP(C_APP_FIXTURE& _Fixture) : m_Fixture(_Fixture)
		{
			Services.sSettingsRegistryRoot = _Fixture.Locations().sRegistryRoot;
			Services.nShowCommand = SW_SHOWNOACTIVATE;
			Services.ShowMessage = [](HWND, const std::wstring&, const std::wstring&, UINT) {};
			Services.BringToFront = [](HWND) {};
			Services.AskLeave = [](HWND) { return(E_LEAVE::Cancel); };
			Services.AskDragDelete = [](HWND) { return(C_DOCUMENT_PAGE::E_DRAG_DELETE_CHOICE::Cancel); };
			Services.TrackContextMenu = [](HMENU, POINT) { return(0U); };
			Services.RunDrag = [](IDataObject*, IDropSource*, DWORD, DWORD* _pEffect)
			{
				if (_pEffect) { *_pEffect = DROPEFFECT_NONE; }
				return(DRAGDROP_S_CANCEL);
			};
			Services.ShowAbout = [](HWND) {};
		}

		~C_HOOKED_APP()
		{
			if (m_App)
			{
				m_App->Shutdown();
				m_App.reset();
				C_APP_FIXTURE::Pump();
			}
			if (m_bEnvironmentChanged)
			{
				::SetEnvironmentVariableW(L"LOCALAPPDATA",
					m_sSavedLocalAppData ? m_sSavedLocalAppData->c_str() : nullptr);
			}
		}

		C_HOOKED_APP(const C_HOOKED_APP&) = delete;
		C_HOOKED_APP& operator=(const C_HOOKED_APP&) = delete;

		void Start(const std::vector<std::wstring>& _Paths = {})
		{
			REQUIRE(pynote::harness::CheckAppIsolation(m_Fixture.Locations(), m_Fixture.Root()).empty());
			wchar_t Buffer[32768] = {};
			const DWORD nLength = ::GetEnvironmentVariableW(
				L"LOCALAPPDATA", Buffer, static_cast<DWORD>(std::size(Buffer)));
			if (nLength != 0) { m_sSavedLocalAppData = std::wstring(Buffer, nLength); }
			m_bEnvironmentChanged = true;
			::SetEnvironmentVariableW(L"LOCALAPPDATA", m_Fixture.Locations().LocalAppData.c_str());
			m_App = std::make_unique<CApplication>(Services);
			pynote::platform::S_WIN32_STARTUP_OPTIONS Options;
			Options.sDatabasePath = m_Fixture.Locations().Database.native();
			Options.Paths = _Paths;
			REQUIRE(m_App->Initialize(::GetModuleHandleW(nullptr), Options) ==
				CApplication::E_INITIALIZE_RESULT::Primary);
			const std::string sIni = m_App->Settings().IniPath();
			const std::filesystem::path Ini(std::u8string(sIni.begin(), sIni.end()));
			REQUIRE(Ini.native().find(m_Fixture.Root().filename().native()) != std::wstring::npos);
			C_APP_FIXTURE::Pump();
		}

		CApplication& App() { return(*m_App); }

		S_APPLICATION_SERVICES Services;

	private:
		C_APP_FIXTURE& m_Fixture;
		std::unique_ptr<CApplication> m_App;
		std::optional<std::wstring> m_sSavedLocalAppData;
		bool m_bEnvironmentChanged{ false };
	};

	C_MAIN& window(CApplication& _App, std::size_t _nIndex) { return(*_App.Windows().at(_nIndex)); }

	std::vector<domain::S_DRAFT> drafts(CApplication& _App, const std::string& _sDocumentId)
	{
		std::vector<domain::S_DRAFT> Result;
		REQUIRE(_App.Repositories().ListDrafts(_sDocumentId, &Result) == storage::E_REPO_RESULT::Ok);
		return(Result);
	}

	std::vector<std::string> workspace_ids(CApplication& _App)
	{
		std::vector<domain::S_WORKSPACE_WINDOW> Rows;
		REQUIRE(_App.Repositories().ListWorkspaceWindows(&Rows) == storage::E_REPO_RESULT::Ok);
		std::vector<std::string> Result;
		for (const auto& Row : Rows) { Result.push_back(Row.sWindowId); }
		std::sort(Result.begin(), Result.end());
		return(Result);
	}

	bool status_has(const C_MAIN& _Window, const std::wstring& _sText)
	{
		return(C_APP_FIXTURE::StatusText(_Window).find(_sText) != std::wstring::npos);
	}

	void type_into(C_MAIN& _Window, const std::string& _sCardId, const std::wstring& _sText = TYPED)
	{
		REQUIRE(_Window.OpenCard(_sCardId));
		C_APP_FIXTURE::Type(_Window, _sText);
		REQUIRE(_Window.DocumentPage().HasDirtySession());
	}

	void deactivate(C_MAIN& _Window) { send_message(_Window.m_hWnd, WM_ACTIVATE, WA_INACTIVE, 0); }

	// 걸린 유휴 타이머의 만료를 직접 보낸다.
	void expire_draft_timers(CApplication& _App)
	{
		const auto Timers = _App.PendingDraftTimers();
		REQUIRE_FALSE(Timers.empty());
		for (const UINT_PTR nTimer : Timers)
		{
			send_message(C_APP_FIXTURE::Dispatcher(), WM_TIMER, nTimer, 0);
		}
	}

	// 실행 취소로 저장본까지 되돌린다.
	void undo_to_clean(C_MAIN& _Window)
	{
		const HWND hEditor = _Window.DocumentPage().EditorHwnd();
		while (_Window.DocumentPage().HasDirtySession() &&
			::SendMessageW(hEditor, EM_CANUNDO, 0, 0) != 0)
		{
			send_message(hEditor, WM_UNDO, 0, 0);
		}
		REQUIRE_FALSE(_Window.DocumentPage().HasDirtySession());
	}

	std::wstring local_time(std::int64_t _nUs)
	{
		const __time64_t nSeconds = _nUs / 1000000;
		std::tm Local{};
		wchar_t Buffer[16]{};
		REQUIRE(::_localtime64_s(&Local, &nSeconds) == 0);
		REQUIRE(std::wcsftime(Buffer, std::size(Buffer), L"%H:%M:%S", &Local) != 0);
		return(Buffer);
	}

	void deny_draft_write(C_APP_FIXTURE& _Fixture)
	{
		_Fixture.Execute("CREATE TRIGGER deny_draft BEFORE INSERT ON drafts "
			"BEGIN SELECT RAISE(ABORT, 'injected draft write'); END");
	}

	void deny_card_save(C_APP_FIXTURE& _Fixture)
	{
		_Fixture.Execute("CREATE TRIGGER deny_save BEFORE UPDATE OF body ON cards "
			"BEGIN SELECT RAISE(ABORT, 'injected save'); END");
	}

	// 해시가 틀린 초안을 심는다 - 복원 후보에서는 걸러지고 카드 열기는 실패한다.
	void plant_bad_draft(storage::C_REPOSITORIES& _Repositories, const S_SEED& _Seed,
		const std::string& _sDraftId)
	{
		domain::S_CARD Card;
		REQUIRE(_Repositories.GetCard(_Seed.sCardId, &Card) == storage::E_REPO_RESULT::Ok);
		domain::S_DRAFT Draft;
		Draft.sId = _sDraftId;
		Draft.sDocumentId = _Seed.sDocumentId;
		Draft.sCardId = _Seed.sCardId;
		Draft.eDraftKind = domain::E_DRAFT_KIND::Edit;
		Draft.sBaseRevisionId = Card.sCurrentRevisionId;
		Draft.sDraftText = "x";
		Draft.sDraftHash = "bogus";
		Draft.nUpdatedAtUs = 1;
		REQUIRE(_Repositories.CreateDraft(Draft) == storage::E_REPO_RESULT::Ok);
	}

	// window-0 이 _Seed 문서를 다시 열 때 그 카드를 편집기에 복원하게 한다.
	void remember_editor_card(C_APP_FIXTURE& _Fixture, const S_SEED& _Seed)
	{
		_Fixture.WithDatabase([&](storage::C_DATABASE& _Database, storage::C_REPOSITORIES& _Repositories)
		{
			application::C_WORKSPACE_STATE_STORE Store(_Database, _Repositories, "window-0");
			application::S_DOCUMENT_UI_STATE State;
			State.sDocumentId = _Seed.sDocumentId;
			State.sEditorCardId = _Seed.sCardId;
			State.nUpdatedAtUs = 1;
			REQUIRE(Store.SaveDocumentUiState(State) == storage::E_REPO_RESULT::Ok);
			plant_bad_draft(_Repositories, _Seed, "bad-draft-" + _Seed.sDocumentId);
		});
	}

	void trash_and_publish(CApplication& _App, const std::string& _sDocumentId)
	{
		domain::S_DOCUMENT Document;
		REQUIRE(_App.Repositories().GetDocument(_sDocumentId, &Document) == storage::E_REPO_RESULT::Ok);
		Document.nTrashedAtUs = 100;
		REQUIRE(_App.Repositories().UpdateDocument(Document) == storage::E_REPO_RESULT::Ok);
		REQUIRE(_App.PublishDocumentChange(_sDocumentId));
		C_APP_FIXTURE::Pump();
	}

	// ---- 모달 상자 구동 (w7_history_view_test 의 방식) ----
	struct S_BOX
	{
		WORD nCommand{ 0 };
		int nTicks{ 0 };
		bool bSeen{ false };
		std::wstring sTitle;
		HWND hOther{};
		bool bOtherEnabled{ true };
		// 있으면 이 조건이 참이 될 때까지(최대 5 초) 상자를 열어 둔다.
		std::function<bool()> Until;
		bool bUntilMet{ false };
	};
	S_BOX g_Box;

	BOOL CALLBACK find_dialog(HWND _hWnd, LPARAM _lParam)
	{
		wchar_t szClass[16]{};
		::GetClassNameW(_hWnd, szClass, 16);
		if (std::wstring(szClass) == L"#32770" && ::IsWindowVisible(_hWnd))
		{
			*reinterpret_cast<HWND*>(_lParam) = _hWnd;
			return(FALSE);
		}
		return(TRUE);
	}

	void CALLBACK drive_box(HWND, UINT, UINT_PTR, DWORD)
	{
		HWND hDialog{};
		::EnumThreadWindows(::GetCurrentThreadId(), &find_dialog, reinterpret_cast<LPARAM>(&hDialog));
		if (!hDialog) { return; }
		if (!g_Box.bSeen)
		{
			g_Box.bSeen = true;
			wchar_t szTitle[128]{};
			::GetWindowTextW(hDialog, szTitle, 128);
			g_Box.sTitle = szTitle;
			if (g_Box.hOther) { g_Box.bOtherEnabled = ::IsWindowEnabled(g_Box.hOther) != FALSE; }
		}
		if (g_Box.Until)
		{
			g_Box.bUntilMet = g_Box.Until();
			if (!g_Box.bUntilMet && ++g_Box.nTicks < 100) { return; }
		}
		::PostMessageW(hDialog, WM_COMMAND, g_Box.nCommand, 0);
	}

	LRESULT CALLBACK block_activation(int _nCode, WPARAM _wParam, LPARAM _lParam)
	{
		if (_nCode == HCBT_ACTIVATE)
		{
			wchar_t szClass[16]{};
			::GetClassNameW(reinterpret_cast<HWND>(_wParam), szClass, 16);
			if (std::wstring(szClass) == L"#32770") { return(1); }
		}
		return(::CallNextHookEx(nullptr, _nCode, _wParam, _lParam));
	}

	class C_BOX_DRIVER final
	{
	public:
		C_BOX_DRIVER(WORD _nCommand, HWND _hOther)
		{
			g_Box = S_BOX{};
			g_Box.nCommand = _nCommand;
			g_Box.hOther = _hOther;
			m_hHook = ::SetWindowsHookExW(WH_CBT, &block_activation, nullptr, ::GetCurrentThreadId());
			m_nTimer = ::SetTimer(nullptr, 0, 50, &drive_box);
		}
		~C_BOX_DRIVER()
		{
			::KillTimer(nullptr, m_nTimer);
			::UnhookWindowsHookEx(m_hHook);
		}
		C_BOX_DRIVER(const C_BOX_DRIVER&) = delete;
		C_BOX_DRIVER& operator=(const C_BOX_DRIVER&) = delete;

	private:
		HHOOK m_hHook{};
		UINT_PTR m_nTimer{};
	};

	// 상자가 열린 사이에 두 번째 프로세스가 파일을 넘긴 자리다. 질문 안에서 처리되게 한다.
	bool deliver_path_now(const std::filesystem::path& _Database, const std::filesystem::path& _File)
	{
		pynote::platform::C_WIN32_SINGLE_INSTANCE Secondary;
		if (Secondary.Acquire(_Database.native(), { _File.native() }) !=
			pynote::platform::C_WIN32_SINGLE_INSTANCE::E_ACQUIRE_RESULT::SecondaryNotified)
		{
			return(false);
		}
		MSG Message{};
		for (int i = 0; i < 500; ++i)
		{
			if (::PeekMessageW(&Message, C_APP_FIXTURE::Dispatcher(),
				OPEN_FILE_MESSAGE, OPEN_FILE_MESSAGE, PM_REMOVE) != FALSE)
			{
				::DispatchMessageW(&Message);
				return(true);
			}
			::Sleep(10);
		}
		return(false);
	}
}

TEST_CASE("PLAN-W6-0077 window deactivation protects the dirty draft without a revision", "[W6-app][PLAN-W6-0077][WTL-CAP-FI-037]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 1);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);

	REQUIRE(Window.OpenCard(Seeds[0].sCardId));
	deactivate(Window);
	// 깨끗한 편집기는 비활성화에서 쓰는 것이 없다.
	CHECK(Fixture.Drafts(Seeds[0].sDocumentId).empty());

	type_into(Window, Seeds[0].sCardId);
	REQUIRE(Fixture.Drafts(Seeds[0].sDocumentId).empty());
	const std::size_t nRevisions = Fixture.RevisionCount(Seeds[0].sCardId);

	deactivate(Window);

	const auto Stored = Fixture.Drafts(Seeds[0].sDocumentId);
	REQUIRE(Stored.size() == 1);
	CHECK(Stored[0].sDraftText.find(TYPED_UTF8) != std::string::npos);
	CHECK(Fixture.RevisionCount(Seeds[0].sCardId) == nRevisions);
	CHECK(Fixture.Card(Seeds[0].sCardId).sBody == u8"확정 본문"_s);
	CHECK(status_has(Window, L"초안 보호됨 " + local_time(Stored[0].nUpdatedAtUs)));
	CHECK(Fixture.Messages.empty());
	CHECK(Fixture.nLeaveAsks == 0);

	CHECK(Window.DocumentPage().Save());
	CHECK(Fixture.RevisionCount(Seeds[0].sCardId) == nRevisions + 1);
	CHECK(status_has(Window, L"모든 변경 저장됨"));
}

TEST_CASE("PLAN-W6-0025 idle draft protection makes no revision until the editor is left", "[W6-app][PLAN-W6-0025]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 1);
	Fixture.Execute("UPDATE data_policy_settings SET draft_idle_ms = 10");
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seeds[0].sCardId));
	const std::size_t nRevisions = Fixture.RevisionCount(Seeds[0].sCardId);

	// 한 글자만 친다 - 여러 글자면 10ms 를 넘긴 입력의 나이 압력이 타이머보다 먼저 쓸 수 있다.
	C_APP_FIXTURE::Type(Window, L"가");
	REQUIRE(Fixture.Drafts(Seeds[0].sDocumentId).empty());

	// 실제 SetTimer 가 낸 WM_TIMER 다.
	REQUIRE(wait_until([&]() { return(!Fixture.Drafts(Seeds[0].sDocumentId).empty()); },
		std::chrono::milliseconds(5000)));
	const auto Stored = Fixture.Drafts(Seeds[0].sDocumentId);
	CHECK(Stored[0].sDraftText.find(u8"가"_s) != std::string::npos);
	CHECK(Fixture.RevisionCount(Seeds[0].sCardId) == nRevisions);
	CHECK(Window.DocumentPage().HasDirtySession());
	CHECK(status_has(Window, L"초안 보호됨 "));
	CHECK(Fixture.App().PendingDraftTimers().empty());

	CHECK(Window.ApproveDocumentLeave());
	CHECK(Fixture.nLeaveAsks == 0);
	CHECK(Fixture.RevisionCount(Seeds[0].sCardId) == nRevisions + 1);
	CHECK(Fixture.Card(Seeds[0].sCardId).sBody.find(u8"가"_s) != std::string::npos);
}

TEST_CASE("PLAN-W6-0026 a card save failure survives a later draft protection", "[W6-app][PLAN-W6-0026]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 1);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	type_into(Window, Seeds[0].sCardId);
	deny_card_save(Fixture);

	// 이탈 보호가 먼저 "초안 보호됨" 을 적고 저장이 실패한다.
	CHECK_FALSE(Window.ApproveDocumentLeave());
	CHECK(status_has(Window, L"저장 실패"));
	CHECK_FALSE(status_has(Window, L"초안 보호됨"));

	C_APP_FIXTURE::Type(Window, L"더");
	expire_draft_timers(Fixture.App());

	const auto Stored = Fixture.Drafts(Seeds[0].sDocumentId);
	REQUIRE(Stored.size() == 1);
	CHECK(Stored[0].sDraftText.find(u8"더"_s) != std::string::npos);
	CHECK(status_has(Window, L"저장 실패"));
	CHECK_FALSE(status_has(Window, L"초안 보호됨"));
}

TEST_CASE("PLAN-W6-0079 the status bar never reports all saved for a dirty or failed editor", "[W6-app][PLAN-W6-0079]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 1);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seeds[0].sCardId));
	REQUIRE(status_has(Window, L"모든 변경 저장됨"));

	C_APP_FIXTURE::Type(Window, TYPED);
	CHECK(status_has(Window, L"편집 중"));
	CHECK_FALSE(status_has(Window, L"모든 변경 저장됨"));

	// 보호된 뒤의 첫 타자는 다시 "편집 중" 이다.
	expire_draft_timers(Fixture.App());
	CHECK(status_has(Window, L"초안 보호됨 "));
	C_APP_FIXTURE::Type(Window, L"!");
	CHECK(status_has(Window, L"편집 중"));
	CHECK_FALSE(status_has(Window, L"초안 보호됨"));

	deny_card_save(Fixture);
	Fixture.LeaveChoice = E_LEAVE::Cancel;
	CHECK_FALSE(Window.ApproveDocumentLeave());
	CHECK(status_has(Window, L"저장 실패"));
	CHECK_FALSE(status_has(Window, L"모든 변경 저장됨"));

	Fixture.LeaveChoice = E_LEAVE::Discard;
	CHECK(Window.ApproveDocumentLeave());
	const HWND hWindow = Window.m_hWnd;
	send_message(hWindow, WM_CLOSE, 0, 0);
	C_APP_FIXTURE::Pump();
	CHECK(::IsWindow(hWindow) == FALSE);
}

// 저장본까지 되돌린 카드를 떠나면 이미 쓴 초안도 사라져 다시 열린다(원본 _release_clean_session).
TEST_CASE("a card undone to its saved text opens again after leaving it", "[W6-app][W6-draft]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed_windows(Fixture, 1)[0];
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	type_into(Window, Seed.sCardId);
	deactivate(Window);
	REQUIRE(Fixture.Drafts(Seed.sDocumentId).size() == 1);
	undo_to_clean(Window);
	send_message(Window.m_hWnd, WM_COMMAND, MAKEWPARAM(IDM_BACK, 0), 0);
	REQUIRE_FALSE(Window.DocumentPage().HasSession());
	REQUIRE(status_has(Window, L"모든 변경 저장됨"));
	REQUIRE(Fixture.Drafts(Seed.sDocumentId).empty());
	REQUIRE(Window.OpenCard(Seed.sCardId));
}

TEST_CASE("a failed draft write shows the original text and keeps an emergency copy", "[W6-app][W6-draft]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 1);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	type_into(Window, Seeds[0].sCardId);
	deny_draft_write(Fixture);
	C_DEBUG_OUTPUT_CAPTURE Debug;

	expire_draft_timers(Fixture.App());

	CHECK(status_has(Window, WRITE_FAILED_PREFIX));
	CHECK(status_has(Window, L"injected draft write"));
	CHECK(Debug.Contains(L"[draft/"));
	const auto Recovery = Fixture.Locations().Database.parent_path() / L"recovery";
	REQUIRE(std::filesystem::exists(Recovery));
	std::string sCopies;
	for (const auto& Entry : std::filesystem::directory_iterator(Recovery))
	{
		std::ifstream Input(Entry.path(), std::ios::binary);
		sCopies.append(std::istreambuf_iterator<char>(Input), std::istreambuf_iterator<char>());
	}
	CHECK(sCopies.find(TYPED_UTF8) != std::string::npos);

	// 다음 타자는 실패 표시를 "편집 중" 으로 덮지 않는다.
	C_APP_FIXTURE::Type(Window, L"!");
	CHECK(status_has(Window, WRITE_FAILED_PREFIX));
	// 비활성화의 보호 실패도 창 전환을 막지 않고 묻지 않는다.
	deactivate(Window);
	CHECK(Fixture.Messages.empty());
	CHECK(Fixture.nLeaveAsks == 0);

	Fixture.Execute("DROP TRIGGER deny_draft");
	C_APP_FIXTURE::Type(Window, L"?");
	expire_draft_timers(Fixture.App());
	CHECK(status_has(Window, L"초안 보호됨 "));

	// 저장에 성공하면 실패 표시는 남지 않는다. 이제 행이 있어 초안 쓰기는 UPDATE 다.
	Fixture.Execute("CREATE TRIGGER deny_draft_update BEFORE UPDATE ON drafts "
		"BEGIN SELECT RAISE(ABORT, 'injected draft write'); END");
	C_APP_FIXTURE::Type(Window, L"#");
	expire_draft_timers(Fixture.App());
	REQUIRE(status_has(Window, WRITE_FAILED_PREFIX));
	Fixture.Execute("DROP TRIGGER deny_draft_update");
	// 저장본으로 되돌려 저장하면 쓸 초안이 없어 "초안 보호됨" 통지 없이 끝난다.
	undo_to_clean(Window);
	CHECK(status_has(Window, WRITE_FAILED_PREFIX));
	CHECK(Window.DocumentPage().Save());
	CHECK(status_has(Window, L"모든 변경 저장됨"));
}

TEST_CASE("the draft idle timer keeps running while a modal box is open", "[W6-app][W6-draft]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 1);
	Fixture.Execute("UPDATE data_policy_settings SET draft_idle_ms = 10");
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seeds[0].sCardId));
	C_APP_FIXTURE::Type(Window, L"가");
	REQUIRE(Fixture.Drafts(Seeds[0].sDocumentId).empty());

	// MB_OK 상자의 단추는 IDCANCEL 로만 닫힌다(돌려주는 값은 IDOK 이다).
	const C_BOX_DRIVER Driver(IDCANCEL, nullptr);
	g_Box.Until = [&]() { return(!Fixture.Drafts(Seeds[0].sDocumentId).empty()); };
	::MessageBoxW(nullptr, L"본문", L"상자", MB_OK);

	CHECK(g_Box.bSeen);
	CHECK(g_Box.bUntilMet);
}

TEST_CASE("draft age pressure uses the injected monotonic clock", "[W6-app][W6-draft]")
{
	CHECK(static_cast<bool>(ProductionServices().DraftAgeClockUs));
	CHECK(static_cast<bool>(ProductionServices().DraftPerformanceClockNs));
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 1);
	std::int64_t nClockUs = 1000000;
	C_HOOKED_APP Hooked(Fixture);
	Hooked.Services.DraftAgeClockUs = [&nClockUs]() { return(nClockUs); };
	Hooked.Start();
	C_MAIN& Window = window(Hooked.App(), 0);
	type_into(Window, Seeds[0].sCardId, L"가");
	REQUIRE(drafts(Hooked.App(), Seeds[0].sDocumentId).empty());

	// 입력이 끊기지 않아도 idle(2000ms)이 지나면 타이머 없이 보호한다.
	nClockUs += 2000000;
	C_APP_FIXTURE::Type(Window, L"나");

	const auto Stored = drafts(Hooked.App(), Seeds[0].sDocumentId);
	REQUIRE(Stored.size() == 1);
	CHECK(Stored[0].sDraftText.find(u8"나"_s) != std::string::npos);
	CHECK(status_has(Window, L"편집 중"));
}

TEST_CASE("a rearmed or cancelled draft timer never fires", "[W6-app][W6-draft]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 2);
	Fixture.Start();
	C_MAIN& First = Fixture.Window(0);
	type_into(First, Seeds[0].sCardId, L"a");
	const auto Old = Fixture.App().PendingDraftTimers();
	REQUIRE(Old.size() == 1);
	C_APP_FIXTURE::Type(First, L"b");
	const auto New = Fixture.App().PendingDraftTimers();
	REQUIRE(New.size() == 1);
	CHECK(Old[0] != New[0]);

	send_message(C_APP_FIXTURE::Dispatcher(), WM_TIMER, Old[0], 0);
	CHECK(Fixture.Drafts(Seeds[0].sDocumentId).empty());

	// 저장본으로 되돌리면 타이머를 거둔다.
	undo_to_clean(First);
	CHECK(Fixture.App().PendingDraftTimers().empty());

	// 창을 닫으면 그 창의 타이머도 없다.
	C_MAIN& Second = Fixture.Window(1);
	type_into(Second, Seeds[1].sCardId);
	REQUIRE(Fixture.App().PendingDraftTimers().size() == 1);
	send_message(Second.m_hWnd, WM_CLOSE, 0, 0);
	C_APP_FIXTURE::Pump();
	REQUIRE(Fixture.WindowCount() == 1);
	CHECK(Fixture.App().PendingDraftTimers().empty());
}

TEST_CASE("session end persists every window without asking or closing", "[W6-app][W6-session]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 2);
	Fixture.Start();
	C_MAIN& First = Fixture.Window(0);
	type_into(Fixture.Window(1), Seeds[1].sCardId);
	REQUIRE(Fixture.App().Repositories().DeleteWorkspaceWindow("window-0") == storage::E_REPO_RESULT::Ok);
	REQUIRE(Fixture.App().Repositories().DeleteWorkspaceWindow("window-1") == storage::E_REPO_RESULT::Ok);

	CHECK(send_message(First.m_hWnd, WM_QUERYENDSESSION, 0, 0) == TRUE);
	send_message(First.m_hWnd, WM_ENDSESSION, FALSE, 0);
	CHECK(workspace_ids(Fixture.App()).empty());

	send_message(First.m_hWnd, WM_ENDSESSION, TRUE, 0);
	send_message(Fixture.Window(1).m_hWnd, WM_ENDSESSION, TRUE, 0);

	CHECK(workspace_ids(Fixture.App()) == std::vector<std::string>{ "window-0", "window-1" });
	CHECK(Fixture.WindowCount() == 2);
	CHECK(Fixture.nLeaveAsks == 0);
	CHECK(Fixture.Messages.empty());

	// 세션 종료 뒤의 닫기는 복원 행을 지우지 않는다(원본 _shutting_down).
	send_message(First.m_hWnd, WM_CLOSE, 0, 0);
	C_APP_FIXTURE::Pump();
	CHECK(Fixture.WindowCount() == 1);
	CHECK(workspace_ids(Fixture.App()) == std::vector<std::string>{ "window-0", "window-1" });
}

TEST_CASE("a window whose replacement page fails holds no document and still closes", "[W6-app][W6-page]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Shown = seed_document(Fixture, u8"보던 문서"_s, 2);
	const S_SEED Broken = seed_document(Fixture, u8"깨진 문서"_s, 1);
	Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
	{
		domain::S_WORKSPACE_WINDOW Saved;
		REQUIRE(_Repositories.SaveWorkspaceWindow("window-0", { Shown.sDocumentId }, Shown.sDocumentId,
			&Saved) == storage::E_REPO_RESULT::Ok);
	});
	remember_editor_card(Fixture, Broken);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(*Window.DocumentId() == Shown.sDocumentId);

	trash_and_publish(Fixture.App(), Shown.sDocumentId);

	CHECK_FALSE(Window.DocumentId().has_value());
	CHECK(C_APP_FIXTURE::StatusText(Window) == EMPTY_STATUS);
	const HWND hWindow = Window.m_hWnd;
	send_message(hWindow, WM_CLOSE, 0, 0);
	// 쥐지 않은 문서의 UI 상태는 닫으면서 덮어쓰지 않는다.
	application::C_WORKSPACE_STATE_STORE Store(
		Fixture.App().Database(), Fixture.App().Repositories(), "window-0");
	application::S_DOCUMENT_UI_STATE State;
	REQUIRE(Store.LoadDocumentUiState(Broken.sDocumentId, &State) == storage::E_REPO_RESULT::Ok);
	CHECK(State.sEditorCardId == std::optional<std::string>(Broken.sCardId));
	C_APP_FIXTURE::Pump();
	CHECK(::IsWindow(hWindow) == FALSE);
}

TEST_CASE("a failed switch and a failed fallback leave no document to short circuit on", "[W6-app][W6-page]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Shown = seed_document(Fixture, u8"보던 문서"_s, 2);
	const S_SEED Broken = seed_document(Fixture, u8"깨진 문서"_s, 1);
	Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
	{
		domain::S_WORKSPACE_WINDOW Saved;
		REQUIRE(_Repositories.SaveWorkspaceWindow("window-0", { Shown.sDocumentId }, Shown.sDocumentId,
			&Saved) == storage::E_REPO_RESULT::Ok);
	});
	remember_editor_card(Fixture, Broken);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Shown.sCardId));
	// 열려 있는 깨끗한 카드의 되돌아올 자리도 깨뜨린다.
	plant_bad_draft(Fixture.App().Repositories(), Shown, "bad-draft-shown");

	CHECK_FALSE(Fixture.App().OpenDocument(Window.Token(), Broken.sDocumentId));
	CHECK_FALSE(Window.DocumentId().has_value());

	REQUIRE(Fixture.App().Repositories().DeleteDraft("bad-draft-shown") == storage::E_REPO_RESULT::Ok);
	CHECK(Fixture.App().OpenDocument(Window.Token(), Shown.sDocumentId));
	CHECK(Window.DocumentId() == std::optional<std::string>(Shown.sDocumentId));
	CHECK(::IsWindow(Window.DocumentPage().EditorHwnd()) != FALSE);
}

TEST_CASE("a window that could not be refilled still closes", "[W6-app][W6-page]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 1);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	Fixture.Execute("CREATE TRIGGER deny_document BEFORE INSERT ON documents "
		"BEGIN SELECT RAISE(ABORT, 'injected document'); END");

	trash_and_publish(Fixture.App(), Seeds[0].sDocumentId);
	REQUIRE_FALSE(Window.DocumentId().has_value());
	const HWND hWindow = Window.m_hWnd;
	send_message(hWindow, WM_CLOSE, 0, 0);

	std::vector<domain::S_WORKSPACE_WINDOW> Rows;
	REQUIRE(Fixture.App().Repositories().ListWorkspaceWindows(&Rows) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Rows.size() == 1);
	CHECK(Rows[0].OpenDocumentIds.empty());
	CHECK_FALSE(Rows[0].sActiveDocumentId.has_value());
	C_APP_FIXTURE::Pump();
	CHECK(::IsWindow(hWindow) == FALSE);
}

TEST_CASE("production message boxes block the other windows of the thread", "[W6-app][W6-modal]")
{
	const S_APPLICATION_SERVICES Services = ProductionServices();
	TestWindow Owner(TestWindowOptions{ L"소유 창", 320, 200, true });
	TestWindow Other(TestWindowOptions{ L"다른 창", 320, 200, true });
	{
		const C_BOX_DRIVER Driver(IDCANCEL, Other.hwnd());
		Services.ShowMessage(Owner.hwnd(), L"알림", L"본문", MB_ICONWARNING);
		CHECK(g_Box.bSeen);
		CHECK_FALSE(g_Box.bOtherEnabled);
		CHECK(::IsWindowEnabled(Other.hwnd()) != FALSE);
		CHECK(::IsWindowEnabled(Owner.hwnd()) != FALSE);
	}
	{
		const C_BOX_DRIVER Driver(IDNO, Other.hwnd());
		CHECK(Services.AskLeave(Owner.hwnd()) == E_LEAVE::Discard);
		CHECK(g_Box.bSeen);
		CHECK_FALSE(g_Box.bOtherEnabled);
		CHECK(::IsWindowEnabled(Other.hwnd()) != FALSE);
	}
	{
		// 시험 실행 파일에는 대화상자 리소스가 없어 곧바로 돌아올 수 있다 - 막고 푼 것만 본다.
		const C_BOX_DRIVER Driver(IDOK, Other.hwnd());
		Other.clear_messages();
		Services.ShowAbout(Owner.hwnd());
		std::vector<WPARAM> Enables;
		for (const auto& Message : Other.messages())
		{
			if (Message.message == WM_ENABLE) { Enables.push_back(Message.wparam); }
		}
		CHECK(Enables == std::vector<WPARAM>{ FALSE, TRUE });
	}
}

TEST_CASE("the page's own leave question blocks the other windows of the thread", "[W6-app][W6-modal]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 1);
	const S_SEED Alone = seed_document(Fixture, u8"홀로 문서"_s, 0);
	Fixture.Start();
	CApplication& App = Fixture.App();
	const HWND hOther = Fixture.Window(0).m_hWnd;
	TestWindow ListHost(TestWindowOptions{ L"목록", 320, 400, false });
	TestWindow EditorHost(TestWindowOptions{ L"편집", 320, 400, false });
	C_DOCUMENT_PAGE Page;
	Page.SetRenderServices(&App.D2DDevice(), &App.BrushCache(), &App.TextEngine());
	REQUIRE(Page.Init(::GetModuleHandleW(nullptr), ListHost.hwnd(), EditorHost.hwnd(),
		App.Database(), App.Repositories(), App.CardService(), App.DraftCoordinator(),
		App.SaveCoordinator(), "window-0", Alone.sDocumentId, {}));
	Page.FocusCardList();
	REQUIRE(Page.RevealCard(Alone.sCardId));
	REQUIRE(Page.OpenSelectedCard());
	send_message(Page.EditorHwnd(), WM_CHAR, L'가', 1);
	REQUIRE(Page.HasDirtySession());

	{
		const C_BOX_DRIVER Driver(IDCANCEL, hOther);
		CHECK(Page.CanLeave() == application::E_LEAVE_RESULT::Denied);
		CHECK(g_Box.bSeen);
		CHECK_FALSE(g_Box.bOtherEnabled);
		CHECK(::IsWindowEnabled(hOther) != FALSE);
	}
	Page.Cleanup();
}

TEST_CASE("the drag delete question blocks the other windows of the thread", "[W6-app][W6-modal]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 2);
	C_HOOKED_APP Hooked(Fixture);
	Hooked.Services.AskDragDelete = {};
	Hooked.Start();
	C_MAIN& Window = window(Hooked.App(), 0);
	const HWND hOther = window(Hooked.App(), 1).m_hWnd;
	type_into(Window, Seeds[0].sCardId);
	C_DOCUMENT_PAGE& Page = Window.DocumentPage();
	bool bDragged = false;
	Page.CardList().SetDragRunner([&](IDataObject*, IDropSource*, DWORD, DWORD* _pEffect)
	{
		bDragged = true;
		static_cast<void>(Page.DeleteDraggedCard(Seeds[0].sCardId));
		if (_pEffect) { *_pEffect = DROPEFFECT_NONE; }
		return(DRAGDROP_S_CANCEL);
	});

	const C_BOX_DRIVER Driver(IDCANCEL, hOther);
	const auto Row = Page.CardList().RowRectDip(0);
	const POINT Start{ Row.nLeft + Row.nWidth / 2, Row.nTop + Row.nHeight / 2 };
	send_message(Page.CardListHwnd(), WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(Start.x, Start.y));
	send_message(Page.CardListHwnd(), WM_MOUSEMOVE, MK_LBUTTON,
		MAKELPARAM(Start.x + CARD_DRAG_DISTANCE_DIP + 20, Start.y));

	REQUIRE(bDragged);
	CHECK(g_Box.bSeen);
	CHECK(g_Box.sTitle == L"편집 중인 카드 삭제");
	CHECK_FALSE(g_Box.bOtherEnabled);
	CHECK(::IsWindowEnabled(hOther) != FALSE);
}

TEST_CASE("the last window is decided after the leave answer and keeps its restoration row", "[W6-app][W6-modal]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 2);
	C_HOOKED_APP Hooked(Fixture);
	Hooked.Services.AskLeave = [&Hooked](HWND)
	{
		// 질문 중에 다른 창이 닫힌다.
		Hooked.App().RequestCloseWindow(window(Hooked.App(), 0).Token());
		return(E_LEAVE::Discard);
	};
	Hooked.Start();
	type_into(window(Hooked.App(), 1), Seeds[1].sCardId);
	deny_card_save(Fixture);
	REQUIRE(workspace_ids(Hooked.App()) == std::vector<std::string>{ "window-0", "window-1" });

	send_message(window(Hooked.App(), 1).m_hWnd, WM_CLOSE, 0, 0);

	CHECK(workspace_ids(Hooked.App()) == std::vector<std::string>{ "window-1" });
	C_APP_FIXTURE::Pump();
	CHECK(C_APP_FIXTURE::NativeMainWindowCount() == 0);
}

TEST_CASE("a new page starts with every source shown", "[W6-app][W6-page]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 1);
	const S_SEED Next = seed_document(Fixture, u8"다음 문서"_s, 0);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	C_DOCUMENT_PAGE& Page = Window.DocumentPage();
	Page.SetSourceFilter(domain::E_CARD_SOURCE::Paste);
	REQUIRE(Page.CardList().Projection()->RowCount() == 0);

	REQUIRE(Fixture.App().OpenDocument(Window.Token(), Next.sDocumentId));

	CHECK_FALSE(Page.SourceFilter().has_value());
	CHECK(Page.CardList().Projection()->RowCount() == 1);
	// 앞 문서의 값이 남으면 같은 값을 다시 골라도 걸리지 않는다.
	Page.SetSourceFilter(domain::E_CARD_SOURCE::Paste);
	CHECK(Page.CardList().Projection()->RowCount() == 0);
}

TEST_CASE("a file path arriving during a question opens when the close is refused", "[W6-app][W6-launch]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 1);
	const auto File = Fixture.Root() / L"held.txt";
	{
		std::ofstream Output(File, std::ios::binary);
		Output << "held file body";
	}
	C_HOOKED_APP Hooked(Fixture);
	bool bDelivered = false;
	std::size_t nWindowsDuringQuestion = 0;
	Hooked.Services.AskLeave = [&](HWND)
	{
		bDelivered = deliver_path_now(Fixture.Locations().Database, File);
		nWindowsDuringQuestion = Hooked.App().Windows().size();
		return(E_LEAVE::Cancel);
	};
	Hooked.Start();
	type_into(window(Hooked.App(), 0), Seeds[0].sCardId);
	deny_card_save(Fixture);

	SECTION("closing the only window")
	{
		send_message(window(Hooked.App(), 0).m_hWnd, WM_CLOSE, 0, 0);
	}
	SECTION("quitting the application")
	{
		Hooked.App().RequestApplicationQuit();
	}

	REQUIRE(bDelivered);
	CHECK(nWindowsDuringQuestion == 1);
	C_APP_FIXTURE::Pump();
	CHECK(Hooked.App().Windows().size() == 2);
}

TEST_CASE("startup files open only after the startup maintenance", "[W6-app][W6-launch]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = seed_windows(Fixture, 1);
	const auto Backups = Fixture.Locations().Database.parent_path() / L"backups";
	C_HOOKED_APP Hooked(Fixture);
	int nMessages = 0;
	bool bBackedUp = false;
	Hooked.Services.ShowMessage = [&](HWND, const std::wstring&, const std::wstring&, UINT)
	{
		++nMessages;
		std::error_code Error;
		bBackedUp = std::filesystem::exists(Backups, Error) && !std::filesystem::is_empty(Backups, Error);
	};
	REQUIRE_FALSE(std::filesystem::exists(Backups));

	Hooked.Start({ (Fixture.Root() / L"missing.txt").native() });

	REQUIRE(nMessages == 1);
	CHECK(bBackedUp);
}
