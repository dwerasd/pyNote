#include <catch_amalgamated.hpp>

#include "CDocumentListShell.h"
#include "CDocumentPage.h"
#include "CSettingsDialog.h"
#include "Resource.h"
#include "pynote/harness/win32_harness.h"

// windows.h 의 CreateEvent 매크로가 repositories.h 의 멤버 이름을 바꾸기 전에 걷는다 -
// 다른 TU(CDocumentPage.cpp·w3_shell_consumer_test.cpp)와 같은 순서 계약이어야 같은
// 바이너리 안에서 멤버 이름이 갈리지 않는다.
#ifdef CreateEvent
#undef CreateEvent
#endif

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/draft_coordinator.h"
#include "pynote/core/application/save_coordinator.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/storage/migration_runner.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/platform/win32_device_settings.h"
#include "pynote/platform/win32_file_system.h"

#include <commctrl.h>
#include <imm.h>
#include <shobjidl_core.h>
#include <sqlite3/sqlite3.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#pragma comment(lib, "NoteExCore")
#pragma comment(lib, "comctl32")

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace shell = pynote::shell;
	namespace storage = pynote::core::storage;
	using pynote::harness::TestWindow;
	using pynote::platform::C_WIN32_DEVICE_SETTINGS;
	using pynote::platform::C_WIN32_FILE_SYSTEM;
	using E_CONTROL = shell::E_SETTINGS_CONTROL;

	std::atomic<unsigned long> g_nSequence{ 0 };

	std::wstring unique_name(const wchar_t* _pszPrefix)
	{
		return(std::wstring(_pszPrefix) + std::to_wstring(::GetCurrentProcessId()) + L"_" +
			std::to_wstring(::GetTickCount64()) + L"_" + std::to_wstring(++g_nSequence));
	}

	std::wstring control_text(HWND _hWnd)
	{
		std::wstring Text(static_cast<std::size_t>(::GetWindowTextLengthW(_hWnd)) + 1, L'\0');
		Text.resize(static_cast<std::size_t>(::GetWindowTextW(_hWnd, Text.data(), static_cast<int>(Text.size()))));
		return(Text);
	}

	// LOCALAPPDATA 를 임시 폴더로 돌려 실제 사용자 설정을 건드리지 않는다.
	class C_TEMP_APP_DATA
	{
	public:
		C_TEMP_APP_DATA()
			: m_Root(std::filesystem::temp_directory_path() / unique_name(L"NoteEx-par2-ui-"))
		{
			std::filesystem::create_directories(m_Root);
			const DWORD nRequired = ::GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
			if (nRequired != 0)
			{
				m_sOld.resize(nRequired);
				m_sOld.resize(::GetEnvironmentVariableW(L"LOCALAPPDATA", m_sOld.data(), nRequired));
			}
			REQUIRE(::SetEnvironmentVariableW(L"LOCALAPPDATA", m_Root.c_str()));
		}

		~C_TEMP_APP_DATA()
		{
			::SetEnvironmentVariableW(L"LOCALAPPDATA", m_sOld.empty() ? nullptr : m_sOld.c_str());
			std::error_code Error;
			std::filesystem::remove_all(m_Root, Error);
		}

		const std::filesystem::path& Root() const { return(m_Root); }
		std::filesystem::path IniPath() const { return(m_Root / L"pyNote" / L"pyNote" / L"NoteEx.ini"); }

	private:
		std::filesystem::path m_Root;
		std::wstring m_sOld;
	};

	class C_SETTINGS_FIXTURE
	{
	public:
		C_SETTINGS_FIXTURE()
			: m_Path(std::filesystem::temp_directory_path() / (unique_name(L"NoteEx-par2-set-") + L".db")),
			  m_Repositories(m_Database),
			  m_Settings(m_FileSystem, L"Software\\pyNote\\par2Tests\\" + unique_name(L"none_")),
			  m_Parent(pynote::harness::TestWindowOptions{ L"par2 settings owner", 960, 700, true })
		{
			REQUIRE(m_Database.Open(m_Path.string()));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, m_Path.string());
			REQUIRE(Runner.Run(m_Database) == storage::E_MIGRATE_RESULT::Ok);
			REQUIRE(m_Settings.Initialize());
		}

		~C_SETTINGS_FIXTURE()
		{
			m_Database.Close();
			std::error_code Error;
			std::filesystem::remove(m_Path, Error);
			std::filesystem::remove(m_Path.string() + "-wal", Error);
			std::filesystem::remove(m_Path.string() + "-shm", Error);
		}

		shell::S_SETTINGS_DIALOG_PORTS Ports()
		{
			shell::S_SETTINGS_DIALOG_PORTS Ports;
			shell::BindDataPolicy(Ports, m_Database);
			Ports.ListFontFamilies = []() {
				return(std::vector<std::wstring>{ L"Arial", L"Consolas", L"Malgun Gothic" });
			};
			Ports.DefaultFontFamily = []() { return(std::wstring(L"Malgun Gothic")); };
			Ports.SettingsApplied = [this]() { ++Applied; };
			Ports.ReportError = [this](const std::wstring& _sMessage) { Errors.push_back(_sMessage); };
			return(Ports);
		}

		shell::S_DATA_POLICY Policy()
		{
			const auto Policy = shell::LoadDataPolicy(m_Database);
			REQUIRE(Policy.has_value());
			return(*Policy);
		}

		// 정책 행 전체를 한 문자열로 - 쓰기가 없었다는 비교에 쓴다.
		std::string PolicyRow()
		{
			sqlite3_stmt* pStmt = nullptr;
			REQUIRE(::sqlite3_prepare_v2(m_Database.Handle(),
				"SELECT draft_idle_ms || '|' || split_policy || '|' || preview_lines || '|' || "
				"backup_interval_hours || '|' || trash_retention_days || '|' || updated_at_us "
				"FROM data_policy_settings WHERE id = 1", -1, &pStmt, nullptr) == SQLITE_OK);
			REQUIRE(::sqlite3_step(pStmt) == SQLITE_ROW);
			const std::string sRow = reinterpret_cast<const char*>(::sqlite3_column_text(pStmt, 0));
			::sqlite3_finalize(pStmt);
			return(sRow);
		}

		std::wstring Text(const char* _pszKey)
		{
			std::wstring sValue;
			REQUIRE(m_Settings.GetString(_pszKey, &sValue));
			return(sValue);
		}

		bool Bool(const char* _pszKey)
		{
			bool bValue = false;
			REQUIRE(m_Settings.GetBool(_pszKey, &bValue));
			return(bValue);
		}

		C_WIN32_DEVICE_SETTINGS& Settings() { return(m_Settings); }
		const std::filesystem::path& DatabasePath() const { return(m_Path); }
		storage::C_DATABASE& Database() { return(m_Database); }
		storage::C_REPOSITORIES& Repositories() { return(m_Repositories); }
		TestWindow& Parent() { return(m_Parent); }
		const C_TEMP_APP_DATA& AppData() const { return(m_AppData); }

		int Applied{ 0 };
		std::vector<std::wstring> Errors;

	private:
		std::filesystem::path m_Path;
		storage::C_DATABASE m_Database;
		storage::C_REPOSITORIES m_Repositories;
		C_TEMP_APP_DATA m_AppData;
		C_WIN32_FILE_SYSTEM m_FileSystem;
		C_WIN32_DEVICE_SETTINGS m_Settings;
		TestWindow m_Parent;
	};

	// 설정 픽스처의 DB 위에 실제 문서 페이지를 세운다.
	class C_PAGE
	{
	public:
		explicit C_PAGE(C_SETTINGS_FIXTURE& _Fixture)
			: m_DraftStore(_Fixture.Database(), _Fixture.Repositories())
		{
			domain::S_DOCUMENT Document;
			Document.sId = "par2-document";
			Document.sTitle = "par2";
			Document.nCreatedAtUs = 1000;
			Document.nUpdatedAtUs = 1000;
			REQUIRE(_Fixture.Repositories().CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
			domain::S_WORKSPACE_WINDOW Workspace;
			REQUIRE(_Fixture.Repositories().SaveWorkspaceWindow(
				"par2-window", { Document.sId }, Document.sId, &Workspace) == storage::E_REPO_RESULT::Ok);
			m_Cards = std::make_unique<app::C_CARD_SERVICE>(_Fixture.Database(), _Fixture.Repositories(), m_Parser,
				[this]() { return(++m_nClock); }, [this]() { return(this->next_id_("card")); });
			m_Drafts = std::make_unique<app::C_DRAFT_COORDINATOR>(m_DraftStore, 2000,
				[this]() { return(++m_nClock); }, [this]() { return(++m_nClock); },
				[this]() { return(++m_nClock * 1000); }, [this]() { return(this->next_id_("draft")); });
			m_Save = std::make_unique<app::C_SAVE_COORDINATOR>(_Fixture.Database(), _Fixture.Repositories(), *m_Drafts,
				[this]() { return(++m_nClock); }, [this]() { return(this->next_id_("save")); });
			const HWND hLeft = ::CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 320, 480,
				_Fixture.Parent().hwnd(), nullptr, ::GetModuleHandleW(nullptr), nullptr);
			const HWND hRight = ::CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 320, 0, 640, 480,
				_Fixture.Parent().hwnd(), nullptr, ::GetModuleHandleW(nullptr), nullptr);
			m_Page = std::make_unique<C_DOCUMENT_PAGE>();
			REQUIRE(m_Page->Init(::GetModuleHandleW(nullptr), hLeft, hRight, _Fixture.Database(),
				_Fixture.Repositories(), *m_Cards, *m_Drafts, *m_Save, "par2-window", Document.sId,
				[](HWND) { return(C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Save); }));
		}

		~C_PAGE() { m_Page.reset(); }

		C_DOCUMENT_PAGE& Page() { return(*m_Page); }

	private:
		std::string next_id_(const char* _pszPrefix)
		{
			return(std::string(_pszPrefix) + "-" + std::to_string(++m_nClock));
		}

		app::C_REPOSITORY_DRAFT_STORE m_DraftStore;
		domain::C_PARAGRAPH_PARSER m_Parser;
		std::unique_ptr<app::C_CARD_SERVICE> m_Cards;
		std::unique_ptr<app::C_DRAFT_COORDINATOR> m_Drafts;
		std::unique_ptr<app::C_SAVE_COORDINATOR> m_Save;
		std::unique_ptr<C_DOCUMENT_PAGE> m_Page;
		std::int64_t m_nClock{ 2000 };
	};

	HINSTANCE module() { return(::GetModuleHandleW(nullptr)); }

	void open(C_SETTINGS_DIALOG& _Dialog, C_SETTINGS_FIXTURE& _Fixture)
	{
		REQUIRE(_Dialog.Open(module(), _Fixture.Parent().hwnd()));
		REQUIRE(_Dialog.IsOpen());
	}

	std::wstring text_of(const C_SETTINGS_DIALOG& _Dialog, E_CONTROL _eControl)
	{
		return(control_text(_Dialog.Control(_eControl)));
	}

	void set_text(const C_SETTINGS_DIALOG& _Dialog, E_CONTROL _eControl, const wchar_t* _pszText)
	{
		::SetWindowTextW(_Dialog.Control(_eControl), _pszText);
	}

	bool checked(const C_SETTINGS_DIALOG& _Dialog)
	{
		return(::SendMessageW(_Dialog.Control(E_CONTROL::MultiSelection), BM_GETCHECK, 0, 0) == BST_CHECKED);
	}

	void set_checked(const C_SETTINGS_DIALOG& _Dialog, bool _bChecked)
	{
		::SendMessageW(_Dialog.Control(E_CONTROL::MultiSelection), BM_SETCHECK,
			_bChecked ? BST_CHECKED : BST_UNCHECKED, 0);
	}

	// 칸 전체를 고른 뒤 한 글자씩 친다.
	void type(const C_SETTINGS_DIALOG& _Dialog, E_CONTROL _eControl, const wchar_t* _pszText)
	{
		const HWND hEdit = _Dialog.Control(_eControl);
		::SendMessageW(hEdit, EM_SETSEL, 0, -1);
		for (const wchar_t* pch = _pszText; *pch; ++pch) { ::SendMessageW(hEdit, WM_CHAR, *pch, 1); }
	}

	void command(const C_SETTINGS_DIALOG& _Dialog, int _nId, E_CONTROL _eControl)
	{
		::SendMessageW(_Dialog.Hwnd(), WM_COMMAND, MAKEWPARAM(_nId, BN_CLICKED),
			reinterpret_cast<LPARAM>(_Dialog.Control(_eControl)));
	}

	// 모든 칸을 저장값과 다르게 바꾼다.
	void change_everything(const C_SETTINGS_DIALOG& _Dialog)
	{
		set_text(_Dialog, E_CONTROL::TimeFormat, L"yyyy-MM-dd HH:mm:ss");
		set_text(_Dialog, E_CONTROL::TimeZone, L"UTC");
		::SendMessageW(_Dialog.Control(E_CONTROL::FontFamily), CB_SETCURSEL, 1, 0);
		set_text(_Dialog, E_CONTROL::FontSize, L"15");
		set_text(_Dialog, E_CONTROL::LineSpacing, L"1.5");
		set_text(_Dialog, E_CONTROL::DraftIdleSeconds, L"3.5");
		set_text(_Dialog, E_CONTROL::PreviewLines, L"9");
		set_checked(_Dialog, true);
		set_text(_Dialog, E_CONTROL::BackupLocation, L"C:/par2/backups");
		set_text(_Dialog, E_CONTROL::BackupInterval, L"12");
		set_text(_Dialog, E_CONTROL::TrashRetentionDays, L"45");
	}

	// 대화상자가 쓰는 장치 키 전부를 한 문자열로 - 메모리 값이 그대로인지 비교한다.
	std::wstring device_values(const C_WIN32_DEVICE_SETTINGS& _Settings)
	{
		std::wstring sValues;
		for (const char* pszKey : { "display/time_format", "display/timezone", "editor/font_family", "backup/location" })
		{
			std::wstring sValue;
			REQUIRE(_Settings.GetString(pszKey, &sValue));
			sValues += sValue + L"|";
		}
		std::int64_t nFontSize = 0;
		double dSpacing = 0.0;
		bool bMulti = true;
		REQUIRE(_Settings.GetInteger("editor/font_size", &nFontSize));
		REQUIRE(_Settings.GetDouble("editor/line_spacing", &dSpacing));
		REQUIRE(_Settings.GetBool("cards/multi_selection_enabled", &bMulti));
		return(sValues + std::to_wstring(nFontSize) + L"|" + std::to_wstring(dSpacing) + L"|" +
			(bMulti ? L"1" : L"0"));
	}

	std::string file_bytes(const std::filesystem::path& _Path)
	{
		std::ifstream Input(_Path, std::ios::binary);
		return(std::string(std::istreambuf_iterator<char>(Input), std::istreambuf_iterator<char>()));
	}

	HWND combo_edit(const C_SETTINGS_DIALOG& _Dialog, E_CONTROL _eControl)
	{
		COMBOBOXINFO Info{ sizeof(Info) };
		REQUIRE(::GetComboBoxInfo(_Dialog.Control(_eControl), &Info));
		return(Info.hwndItem);
	}

	std::pair<DWORD, DWORD> selection(HWND _hEdit)
	{
		DWORD nStart = 0;
		DWORD nEnd = 0;
		::SendMessageW(_hEdit, EM_GETSEL, reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd));
		return(std::make_pair(nStart, nEnd));
	}

	void chars(HWND _hEdit, const wchar_t* _pszText)
	{
		for (const wchar_t* pch = _pszText; *pch; ++pch) { ::SendMessageW(_hEdit, WM_CHAR, *pch, 1); }
	}

	// 전체를 고르고 한 글자씩 친다.
	void retype(HWND _hEdit, const wchar_t* _pszText)
	{
		::SendMessageW(_hEdit, EM_SETSEL, 0, -1);
		chars(_hEdit, _pszText);
	}

	// 대화상자가 없어지는 순간의 다른 창 상태를 적는다.
	struct S_AT_DESTROY { HWND hOther; HWND hOwner; bool bOther; bool bOwner; bool bSeen; };
	LRESULT CALLBACK enabled_at_destroy(HWND _hWnd, UINT _uMessage, WPARAM _wParam, LPARAM _lParam,
		UINT_PTR _nId, DWORD_PTR _nReference)
	{
		if (_uMessage == WM_DESTROY)
		{
			auto* pState = reinterpret_cast<S_AT_DESTROY*>(_nReference);
			pState->bOther = ::IsWindowEnabled(pState->hOther) != FALSE;
			pState->bOwner = ::IsWindowEnabled(pState->hOwner) != FALSE;
			pState->bSeen = true;
		}
		else if (_uMessage == WM_NCDESTROY) { ::RemoveWindowSubclass(_hWnd, &enabled_at_destroy, _nId); }
		return(::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam));
	}

	// 이 스레드의 키 상태표만 바꾼다(실제 입력은 만들지 않는다).
	void hold_keys(std::initializer_list<int> _Keys)
	{
		BYTE State[256]{};
		REQUIRE(::GetKeyboardState(State));
		for (const int nKey : { VK_SHIFT, VK_CONTROL, VK_MENU }) { State[nKey] &= 0x7f; }
		for (const int nKey : _Keys) { State[nKey] |= 0x80; }
		REQUIRE(::SetKeyboardState(State));
	}

	// 모달 루프가 닫히지 않으면 시험이 멈추는 대신 실패하게 한다. 동시에 하나만 쓴다.
	class C_MODAL_WATCHDOG
	{
	public:
		explicit C_MODAL_WATCHDOG(C_SETTINGS_DIALOG& _Dialog, UINT _nLimitMs = 10000)
		{
			s_pDialog = &_Dialog;
			s_bFired = false;
			m_nTimer = ::SetTimer(nullptr, 0, _nLimitMs, &C_MODAL_WATCHDOG::expire_);
			REQUIRE(m_nTimer != 0);
		}
		~C_MODAL_WATCHDOG() { ::KillTimer(nullptr, m_nTimer); s_pDialog = nullptr; }
		bool Fired() const { return(s_bFired); }

	private:
		static void CALLBACK expire_(HWND, UINT, UINT_PTR, DWORD)
		{
			s_bFired = true;
			if (s_pDialog) { s_pDialog->Cancel(); }
		}

		inline static C_SETTINGS_DIALOG* s_pDialog{ nullptr };
		inline static bool s_bFired{ false };
		UINT_PTR m_nTimer{ 0 };
	};

	// RunModal 안에서 한 박자에 한 단계씩 돌린다. 앞 단계에서 부친 키는 다음 박자 전에 처리된다.
	bool run_modal(C_SETTINGS_DIALOG& _Dialog, C_SETTINGS_FIXTURE& _Fixture,
		const std::vector<std::function<void()>>& _Steps, std::size_t* _pnDone = nullptr)
	{
		const HWND hOwner = _Fixture.Parent().hwnd();
		std::size_t nStep = 0;
		_Fixture.Parent().set_handler([&](UINT _uMessage, WPARAM _wParam, LPARAM, LRESULT& _nResult) {
			if (_uMessage != WM_TIMER) { return(false); }
			if (nStep < _Steps.size() && _Dialog.IsOpen()) { _Steps[nStep++](); }
			else { ::KillTimer(hOwner, _wParam); }
			_nResult = 0;
			return(true);
		});
		BYTE Saved[256]{};
		REQUIRE(::GetKeyboardState(Saved));
		bool bAccepted = false;
		{
			const C_MODAL_WATCHDOG Watchdog(_Dialog);
			::SetTimer(hOwner, 1, 30, nullptr);
			bAccepted = _Dialog.RunModal(module(), hOwner);
			::KillTimer(hOwner, 1);
			CHECK_FALSE(Watchdog.Fired());
		}
		::SetKeyboardState(Saved);
		_Fixture.Parent().set_handler(nullptr);
		if (_pnDone) { *_pnDone = nStep; }
		return(bAccepted);
	}
}

TEST_CASE("PLAN-W3-0008 settings dialog saves and cancels the option (dialog half)",
	"[par2-settings][PLAN-W3-0008][WTL-CAP-FI-114]")
{
	C_SETTINGS_FIXTURE Fixture;
	{
		C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
		open(Dialog, Fixture);
		CHECK_FALSE(checked(Dialog));
		set_checked(Dialog, true);
		REQUIRE(Dialog.Apply());
		CHECK_FALSE(Dialog.IsOpen());
	}
	CHECK(Fixture.Bool("cards/multi_selection_enabled"));
	{
		C_SETTINGS_DIALOG Reopened(Fixture.Settings(), Fixture.Ports());
		open(Reopened, Fixture);
		CHECK(checked(Reopened));
		set_checked(Reopened, false);
		Reopened.Cancel();
		CHECK_FALSE(Reopened.IsOpen());
	}
	CHECK(Fixture.Bool("cards/multi_selection_enabled"));

	// 저장된 값으로 만든 페이지는 확장 선택이다.
	C_PAGE Page(Fixture);
	const HMENU hMenu = shell::CreateRuntimeMenu();
	REQUIRE(hMenu);
	REQUIRE(shell::SyncMultiSelection(Fixture.Settings(), hMenu, Page.Page()));
	CHECK(Page.Page().MultiSelectionEnabled());
	::DestroyMenu(hMenu);
}

TEST_CASE("PLAN-W3-0010 opening settings wires the dialog back to the window (dialog half)",
	"[par2-settings][PLAN-W3-0010]")
{
	C_SETTINGS_FIXTURE Fixture;
	C_PAGE Page(Fixture);
	const HMENU hMenu = shell::CreateRuntimeMenu();
	REQUIRE(hMenu);
	REQUIRE(shell::SyncMultiSelection(Fixture.Settings(), hMenu, Page.Page()));
	REQUIRE_FALSE(Page.Page().MultiSelectionEnabled());

	// 창 쪽 배선(CMain)이 SettingsApplied 에서 할 일을 시험이 대신한다.
	bool bSynced = false;
	auto Ports = Fixture.Ports();
	Ports.SettingsApplied = [&]() {
		bSynced = shell::SyncMultiSelection(Fixture.Settings(), hMenu, Page.Page());
	};
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Ports);
	open(Dialog, Fixture);
	set_checked(Dialog, true);
	REQUIRE(Dialog.Apply());

	CHECK(bSynced);
	CHECK(Page.Page().MultiSelectionEnabled());
	::DestroyMenu(hMenu);
}

TEST_CASE("PLAN-W3-0012 both multi selection entry points are actually reachable (dialog half)",
	"[par2-settings][PLAN-W3-0012]")
{
	C_SETTINGS_FIXTURE Fixture;
	const HMENU hMenu = shell::CreateRuntimeMenu();
	REQUIRE(hMenu);
	// 원본은 항목이 "보기" 메뉴에 있는지 본다 - 메뉴 막대 어딘가가 아니라 그 하위 메뉴다.
	HMENU hView = nullptr;
	for (int i = 0; i < ::GetMenuItemCount(hMenu); ++i)
	{
		wchar_t Title[32]{};
		::GetMenuStringW(hMenu, static_cast<UINT>(i), Title, 32, MF_BYPOSITION);
		if (std::wstring(Title) == L"보기") { hView = ::GetSubMenu(hMenu, i); }
	}
	REQUIRE(hView);
	CHECK(::GetMenuState(hView, IDM_MULTI_SELECTION, MF_BYCOMMAND) != static_cast<UINT>(-1));
	::DestroyMenu(hMenu);

	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
	open(Dialog, Fixture);
	const HWND hCheck = Dialog.Control(E_CONTROL::MultiSelection);
	REQUIRE(hCheck);
	CHECK(::IsWindowVisible(hCheck));
	CHECK(::IsWindowEnabled(hCheck));
	CHECK(control_text(hCheck) == L"여러 카드를 함께 선택");
}

TEST_CASE("PLAN-W3-0029 settings dialog persists every P0 value (dialog half)",
	"[par2-settings][PLAN-W3-0029][WTL-CAP-PD-038][WTL-CAP-FI-031][WTL-CAP-FI-112]")
{
	C_SETTINGS_FIXTURE Fixture;
	const std::string sSplit = Fixture.Policy().sSplitPolicy;
	std::int64_t nIdleAtNotice = 0;
	auto Ports = Fixture.Ports();
	Ports.SettingsApplied = [&]() {
		++Fixture.Applied;
		// 알림 시점에는 이미 저장돼 있어야 응용이 새 값을 읽는다.
		nIdleAtNotice = Fixture.Policy().nDraftIdleMs;
	};
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Ports);
	open(Dialog, Fixture);
	change_everything(Dialog);
	command(Dialog, IDOK, E_CONTROL::Save);

	CHECK_FALSE(Dialog.IsOpen());
	CHECK(Fixture.Applied == 1);
	CHECK(nIdleAtNotice == 3500);
	CHECK(Fixture.Errors.empty());
	CHECK(Fixture.Text("display/time_format") == L"yyyy-MM-dd HH:mm:ss");
	CHECK(Fixture.Text("display/timezone") == L"UTC");
	CHECK(Fixture.Text("editor/font_family") == L"Consolas");
	std::int64_t nFontSize = 0;
	REQUIRE(Fixture.Settings().GetInteger("editor/font_size", &nFontSize));
	CHECK(nFontSize == 15);
	double dSpacing = 0.0;
	REQUIRE(Fixture.Settings().GetDouble("editor/line_spacing", &dSpacing));
	CHECK(dSpacing == 1.5);
	CHECK(Fixture.Text("backup/location") == L"C:/par2/backups");
	const auto Policy = Fixture.Policy();
	CHECK(Policy.nDraftIdleMs == 3500);
	CHECK(Policy.sSplitPolicy == sSplit);
	CHECK(Policy.nPreviewLines == 9);
	CHECK(Policy.dBackupIntervalHours == 12.0);
	CHECK(Policy.nTrashRetentionDays == 45);
	// 장치 값은 파일까지 내려간다.
	CHECK(std::filesystem::exists(Fixture.AppData().IniPath()));
	// 장치 설정과 데이터 정책은 갈려 산다 - 장치 파일에는 정책 키가 없다(값은 16진이라 키로 본다).
	const std::string sIni = file_bytes(Fixture.AppData().IniPath());
	CHECK(sIni.find("cards/multi_selection_enabled=") != std::string::npos);
	CHECK(sIni.find("backup/location=") != std::string::npos);
	for (const char* pszPolicy : { "idle", "split", "preview", "interval", "retention" })
	{
		INFO(pszPolicy);
		CHECK(sIni.find(pszPolicy) == std::string::npos);
	}
	C_WIN32_FILE_SYSTEM FileSystem;
	C_WIN32_DEVICE_SETTINGS Reopened(FileSystem, L"Software\\pyNote\\par2Tests\\" + unique_name(L"none_"));
	REQUIRE(Reopened.Initialize());
	std::wstring sZone;
	REQUIRE(Reopened.GetString("display/timezone", &sZone));
	CHECK(sZone == L"UTC");
}

TEST_CASE("PAR2-SETTINGS cancel escape and close write nothing", "[par2-settings]")
{
	C_SETTINGS_FIXTURE Fixture;
	const std::string sRow = Fixture.PolicyRow();
	const std::wstring sValues = device_values(Fixture.Settings());
	const std::string sIni = file_bytes(Fixture.AppData().IniPath());
	REQUIRE_FALSE(sIni.empty());
	const auto Written = std::filesystem::last_write_time(Fixture.AppData().IniPath());

	for (int nPath = 0; nPath < 3; ++nPath)
	{
		C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
		open(Dialog, Fixture);
		change_everything(Dialog);
		if (nPath == 0) { command(Dialog, IDCANCEL, E_CONTROL::Cancel); }
		else if (nPath == 1) { ::SendMessageW(Dialog.Hwnd(), WM_CLOSE, 0, 0); }
		else { Dialog.Cancel(); }
		CHECK_FALSE(Dialog.IsOpen());
	}
	{
		// Esc 는 모달 루프가 처리한다. 글 입력 칸에서 누른다.
		C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
		CHECK_FALSE(run_modal(Dialog, Fixture, { [&]() {
			change_everything(Dialog);
			const HWND hEdit = Dialog.Control(E_CONTROL::BackupLocation);
			::SetFocus(hEdit);
			::PostMessageW(hEdit, WM_KEYDOWN, VK_ESCAPE, 1);
		} }));
		CHECK_FALSE(Dialog.IsOpen());
	}

	CHECK(Fixture.PolicyRow() == sRow);
	CHECK(Fixture.Applied == 0);
	CHECK(device_values(Fixture.Settings()) == sValues);
	CHECK(file_bytes(Fixture.AppData().IniPath()) == sIni);
	CHECK(std::filesystem::last_write_time(Fixture.AppData().IniPath()) == Written);
}

TEST_CASE("PAR2-SETTINGS fields show the original order wording and defaults", "[par2-settings]")
{
	C_SETTINGS_FIXTURE Fixture;
	const auto Policy = Fixture.Policy();
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
	open(Dialog, Fixture);

	CHECK(control_text(Dialog.Hwnd()) == L"설정");
	CHECK(text_of(Dialog, E_CONTROL::TimeFormat) == L"yyyy-MM-dd HH:mm");
	CHECK(text_of(Dialog, E_CONTROL::TimeZone) == L"system");
	CHECK(text_of(Dialog, E_CONTROL::FontFamily) == L"Malgun Gothic");
	CHECK(text_of(Dialog, E_CONTROL::FontSize) == L"11");
	CHECK(text_of(Dialog, E_CONTROL::LineSpacing) == L"1.00");
	wchar_t Idle[32]{};
	::swprintf_s(Idle, L"%.2f", static_cast<double>(Policy.nDraftIdleMs) / 1000.0);
	CHECK(text_of(Dialog, E_CONTROL::DraftIdleSeconds) == Idle);
	CHECK(text_of(Dialog, E_CONTROL::PreviewLines) == std::to_wstring(Policy.nPreviewLines));
	CHECK(text_of(Dialog, E_CONTROL::TrashRetentionDays) == std::to_wstring(Policy.nTrashRetentionDays));
	CHECK(text_of(Dialog, E_CONTROL::BackupLocation).empty());
	CHECK(text_of(Dialog, E_CONTROL::BackupBrowse) == L"찾아보기…");
	CHECK(text_of(Dialog, E_CONTROL::Save) == L"저장");
	CHECK(text_of(Dialog, E_CONTROL::Cancel) == L"Cancel");

	const auto items = [&Dialog](E_CONTROL _eControl) {
		std::vector<std::wstring> Items;
		const HWND hCombo = Dialog.Control(_eControl);
		const auto nCount = ::SendMessageW(hCombo, CB_GETCOUNT, 0, 0);
		for (LRESULT i = 0; i < nCount; ++i)
		{
			wchar_t Buffer[128]{};
			::SendMessageW(hCombo, CB_GETLBTEXT, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(Buffer));
			Items.emplace_back(Buffer);
		}
		return(Items);
	};
	CHECK(items(E_CONTROL::TimeFormat) == std::vector<std::wstring>{
		L"yyyy-MM-dd HH:mm", L"yyyy-MM-dd HH:mm:ss", L"yyyy년 M월 d일 AP h:mm" });
	CHECK(items(E_CONTROL::TimeZone) == std::vector<std::wstring>{ L"system", L"UTC", L"Asia/Seoul" });

	// 창 안의 정적 글이 원본 행 이름과 접미사를 순서대로 지닌다.
	std::vector<std::wstring> Statics;
	for (HWND hChild = ::GetWindow(Dialog.Hwnd(), GW_CHILD); hChild; hChild = ::GetWindow(hChild, GW_HWNDNEXT))
	{
		wchar_t Class[32]{};
		::GetClassNameW(hChild, Class, 32);
		if (::_wcsicmp(Class, L"Static") == 0) { Statics.push_back(control_text(hChild)); }
	}
	CHECK(Statics == std::vector<std::wstring>{ L"시간 표시 형식", L"시간대", L"글꼴", L"글자 크기", L"줄 간격",
		L"초안 보호 유휴 시간", L"카드 미리보기 줄 수", L"카드 다중 선택", L"백업 위치", L"백업 주기", L"시간",
		L"휴지통 보존 기간", L"일" });

	// Tab 순서는 원본 행 순서다.
	const E_CONTROL Order[] = { E_CONTROL::TimeFormat, E_CONTROL::TimeZone, E_CONTROL::FontFamily,
		E_CONTROL::FontSize, E_CONTROL::LineSpacing, E_CONTROL::DraftIdleSeconds, E_CONTROL::PreviewLines,
		E_CONTROL::MultiSelection, E_CONTROL::BackupLocation, E_CONTROL::BackupBrowse,
		E_CONTROL::BackupInterval, E_CONTROL::TrashRetentionDays, E_CONTROL::Save, E_CONTROL::Cancel };
	for (std::size_t i = 0; i + 1 < std::size(Order); ++i)
	{
		INFO("tab " << i);
		CHECK(::GetNextDlgTabItem(Dialog.Hwnd(), Dialog.Control(Order[i]), FALSE) == Dialog.Control(Order[i + 1]));
	}

	// 다중 선택 도움말. 매니페스트 없는 comctl 에서 등록이 실제로 되었는지 본다.
	HWND hTip = nullptr;
	while ((hTip = ::FindWindowExW(nullptr, hTip, TOOLTIPS_CLASSW, nullptr)) != nullptr)
	{
		if (::GetWindow(hTip, GW_OWNER) == Dialog.Hwnd()) { break; }
	}
	REQUIRE(hTip);
	REQUIRE(::SendMessageW(hTip, TTM_GETTOOLCOUNT, 0, 0) == 1);
	wchar_t TipText[128]{};
	TOOLINFOW Tool{};
	Tool.cbSize = TTTOOLINFOW_V1_SIZE;
	Tool.lpszText = TipText;
	REQUIRE(::SendMessageW(hTip, TTM_ENUMTOOLSW, 0, reinterpret_cast<LPARAM>(&Tool)));
	CHECK(Tool.uId == reinterpret_cast<UINT_PTR>(Dialog.Control(E_CONTROL::MultiSelection)));
	CHECK(std::wstring(TipText) == L"끄면 카드 목록에서 한 번에 한 장만 선택합니다.");
}

TEST_CASE("PAR2-SETTINGS out of range input is refused as the original spin boxes refuse it",
	"[par2-settings][WTL-CAP-FI-110][WTL-CAP-FI-113][WTL-CAP-FI-117]")
{
	C_SETTINGS_FIXTURE Fixture;
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
	open(Dialog, Fixture);
	const auto commit = [&Dialog](E_CONTROL _eControl) {
		::SendMessageW(Dialog.Hwnd(), WM_COMMAND, MAKEWPARAM(0, EN_KILLFOCUS),
			reinterpret_cast<LPARAM>(Dialog.Control(_eControl)));
	};

	// 8~72 칸: 범위에 못 미친 "5" 는 확정 때 이전 값으로 돌아간다.
	type(Dialog, E_CONTROL::FontSize, L"5");
	CHECK(text_of(Dialog, E_CONTROL::FontSize) == L"5");
	commit(E_CONTROL::FontSize);
	CHECK(text_of(Dialog, E_CONTROL::FontSize) == L"11");
	// 셋째 글자는 받지 않는다.
	type(Dialog, E_CONTROL::FontSize, L"100");
	CHECK(text_of(Dialog, E_CONTROL::FontSize) == L"10");
	// 글자와 음수 부호는 받지 않는다.
	type(Dialog, E_CONTROL::FontSize, L"a-9");
	CHECK(text_of(Dialog, E_CONTROL::FontSize) == L"9");

	type(Dialog, E_CONTROL::LineSpacing, L"0.5");
	commit(E_CONTROL::LineSpacing);
	CHECK(text_of(Dialog, E_CONTROL::LineSpacing) == L"1.00");
	type(Dialog, E_CONTROL::LineSpacing, L"1.257");
	CHECK(text_of(Dialog, E_CONTROL::LineSpacing) == L"1.25");
	type(Dialog, E_CONTROL::TrashRetentionDays, L"3651");
	CHECK(text_of(Dialog, E_CONTROL::TrashRetentionDays) == L"365");

	// 거절된 글자는 캐럿을 옮기지 않는다.
	const HWND hRetention = Dialog.Control(E_CONTROL::TrashRetentionDays);
	::SendMessageW(hRetention, EM_SETSEL, 1, 1);
	::SendMessageW(hRetention, WM_CHAR, L'x', 1);
	DWORD nStart = 0;
	DWORD nEnd = 0;
	::SendMessageW(hRetention, EM_GETSEL, reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd));
	CHECK(nStart == 1);
	CHECK(nEnd == 1);

	// 덜 친 칸을 둔 채 저장하면 마지막으로 받아들인 값이 저장된다.
	type(Dialog, E_CONTROL::PreviewLines, L"7");
	type(Dialog, E_CONTROL::PreviewLines, L"0");
	REQUIRE(Dialog.Apply());
	CHECK(Fixture.Policy().nPreviewLines == 7);
	CHECK(Fixture.Policy().nTrashRetentionDays == 365);
	std::int64_t nFontSize = 0;
	REQUIRE(Fixture.Settings().GetInteger("editor/font_size", &nFontSize));
	CHECK(nFontSize == 9);
}

TEST_CASE("PAR2-SETTINGS steps clamp and stored values outside the range are bounded", "[par2-settings][WTL-CAP-FI-111]")
{
	C_SETTINGS_FIXTURE Fixture;
	Fixture.Settings().SetInt("editor/font_size", 200);
	REQUIRE(Fixture.Settings().SetDouble("editor/line_spacing", 0.1));
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
	open(Dialog, Fixture);
	CHECK(text_of(Dialog, E_CONTROL::FontSize) == L"72");
	CHECK(text_of(Dialog, E_CONTROL::LineSpacing) == L"0.80");

	const auto key = [&Dialog](E_CONTROL _eControl, WPARAM _nKey) {
		::SendMessageW(Dialog.Control(_eControl), WM_KEYDOWN, _nKey, 1);
	};
	key(E_CONTROL::LineSpacing, VK_UP);
	CHECK(text_of(Dialog, E_CONTROL::LineSpacing) == L"0.90");
	key(E_CONTROL::LineSpacing, VK_DOWN);
	key(E_CONTROL::LineSpacing, VK_DOWN);
	CHECK(text_of(Dialog, E_CONTROL::LineSpacing) == L"0.80");
	set_text(Dialog, E_CONTROL::LineSpacing, L"2.95");
	key(E_CONTROL::LineSpacing, VK_UP);
	CHECK(text_of(Dialog, E_CONTROL::LineSpacing) == L"3.00");
	key(E_CONTROL::DraftIdleSeconds, VK_PRIOR);
	CHECK(text_of(Dialog, E_CONTROL::DraftIdleSeconds) == L"7.00");
	::SendMessageW(Dialog.Control(E_CONTROL::PreviewLines), WM_MOUSEWHEEL, MAKEWPARAM(0, WHEEL_DELTA), 0);
	const std::wstring sPreview = std::to_wstring(Fixture.Policy().nPreviewLines + 1);
	CHECK(text_of(Dialog, E_CONTROL::PreviewLines) == sPreview);

	// 위·아래 단추. 스핀 컨트롤은 입력 칸 바로 다음 형제다.
	const HWND hSpin = ::GetWindow(Dialog.Control(E_CONTROL::BackupInterval), GW_HWNDNEXT);
	NMUPDOWN Delta{};
	Delta.hdr.hwndFrom = hSpin;
	Delta.hdr.code = UDN_DELTAPOS;
	Delta.iDelta = 1;
	CHECK(::SendMessageW(Dialog.Hwnd(), WM_NOTIFY, 0, reinterpret_cast<LPARAM>(&Delta)) == TRUE);
	CHECK(text_of(Dialog, E_CONTROL::BackupInterval) == L"25.00");
}

TEST_CASE("PAR2-SETTINGS editable combos and backup location follow the original text rules",
	"[par2-settings][WTL-CAP-FI-107][WTL-CAP-FI-115]")
{
	C_SETTINGS_FIXTURE Fixture;
	REQUIRE(Fixture.Settings().SetString("editor/font_family", L"Not Installed Sans"));
	std::vector<std::wstring> Starts;
	std::optional<std::wstring> Picked;
	auto Ports = Fixture.Ports();
	Ports.PickFolder = [&](HWND, const std::wstring& _sStart) {
		Starts.push_back(_sStart);
		return(Picked);
	};
	{
		C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Ports);
		open(Dialog, Fixture);
		// 설치되지 않은 글꼴은 그 이름을 보이고 손대지 않으면 값을 지킨다.
		CHECK(text_of(Dialog, E_CONTROL::FontFamily) == L"Not Installed Sans");
		command(Dialog, 0, E_CONTROL::BackupBrowse);
		CHECK(text_of(Dialog, E_CONTROL::BackupLocation).empty());
		Picked = L"D:\\par2\\backup folder";
		command(Dialog, 0, E_CONTROL::BackupBrowse);
		CHECK(text_of(Dialog, E_CONTROL::BackupLocation) == L"D:/par2/backup folder");
		Picked = std::nullopt;
		command(Dialog, 0, E_CONTROL::BackupBrowse);
		CHECK(text_of(Dialog, E_CONTROL::BackupLocation) == L"D:/par2/backup folder");

		set_text(Dialog, E_CONTROL::TimeZone, L"utc");
		set_text(Dialog, E_CONTROL::TimeFormat, L"yyyy");
		set_text(Dialog, E_CONTROL::BackupLocation, L"　 D:/x y \t");
		REQUIRE(Dialog.Apply());
	}
	REQUIRE(Starts.size() == 3);
	wchar_t Home[32768]{};
	::GetEnvironmentVariableW(L"USERPROFILE", Home, 32768);
	CHECK(Starts[0] == Home);
	CHECK(Starts[2] == L"D:/par2/backup folder");
	CHECK(Fixture.Text("editor/font_family") == L"Not Installed Sans");
	CHECK(Fixture.Text("display/timezone") == L"UTC");
	CHECK(Fixture.Text("display/time_format") == L"yyyy");
	CHECK(Fixture.Text("backup/location") == L"D:/x y");
	{
		C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
		open(Dialog, Fixture);
		// 찾아보기 주입이 없으면 아무 일도 없다.
		command(Dialog, 0, E_CONTROL::BackupBrowse);
		CHECK(text_of(Dialog, E_CONTROL::BackupLocation) == L"D:/x y");
		set_text(Dialog, E_CONTROL::TimeZone, L"u");
		set_text(Dialog, E_CONTROL::FontFamily, L"consolas");
		REQUIRE(Dialog.Apply());
	}
	CHECK(Fixture.Text("display/timezone") == L"u");
	CHECK(Fixture.Text("editor/font_family") == L"Consolas");
}

TEST_CASE("PAR2-SETTINGS failures keep the dialog honest", "[par2-settings]")
{
	C_SETTINGS_FIXTURE Fixture;
	{
		auto Ports = Fixture.Ports();
		Ports.LoadPolicy = []() { return(std::optional<shell::S_DATA_POLICY>()); };
		C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Ports);
		CHECK_FALSE(Dialog.Open(module(), Fixture.Parent().hwnd()));
		CHECK_FALSE(Dialog.IsOpen());
		CHECK(Fixture.Errors.size() == 1);
		CHECK_FALSE(Dialog.Apply());
	}
	const std::string sRow = Fixture.PolicyRow();
	auto Ports = Fixture.Ports();
	Ports.SavePolicy = [](const shell::S_DATA_POLICY&) { return(false); };
	Ports.PolicyError = []() { return(std::string(reinterpret_cast<const char*>(u8"저장 거부 사유"))); };
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Ports);
	open(Dialog, Fixture);
	set_text(Dialog, E_CONTROL::TimeZone, L"UTC");
	CHECK_FALSE(Dialog.Apply());
	CHECK(Dialog.IsOpen());
	CHECK(Fixture.Applied == 0);
	REQUIRE(Fixture.Errors.size() == 2);
	CHECK(Fixture.Errors.back() == L"데이터 정책을 저장하지 못했습니다. 저장 거부 사유");
	CHECK(Fixture.PolicyRow() == sRow);
	// 원본 QSettings.setValue 는 정책 저장 예외 뒤에도 남는다.
	CHECK(Fixture.Text("display/timezone") == L"UTC");
}

TEST_CASE("PAR2-SETTINGS modal run disables the owner and Enter saves while Escape cancels",
	"[par2-settings]")
{
	C_SETTINGS_FIXTURE Fixture;
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
	const HWND hOwner = Fixture.Parent().hwnd();
	WPARAM nKey = VK_ESCAPE;
	bool bOwnerDisabled = false;
	Fixture.Parent().set_handler([&](UINT _uMessage, WPARAM _wParam, LPARAM, LRESULT& _nResult) {
		if (_uMessage != WM_TIMER) { return(false); }
		::KillTimer(hOwner, _wParam);
		bOwnerDisabled = !::IsWindowEnabled(hOwner);
		if (Dialog.IsOpen())
		{
			set_checked(Dialog, true);
			::PostMessageW(Dialog.Control(E_CONTROL::FontSize), WM_KEYDOWN, nKey, 1);
		}
		_nResult = 0;
		return(true);
	});

	// 키 처리가 깨지면 모달 루프가 끝나지 않는다 - 감시 타이머가 닫고 실패로 남긴다.
	const C_MODAL_WATCHDOG Watchdog(Dialog, 20000);
	::SetTimer(hOwner, 1, 10, nullptr);
	CHECK_FALSE(Dialog.RunModal(module(), hOwner));
	CHECK_FALSE(Watchdog.Fired());
	CHECK(bOwnerDisabled);
	CHECK(::IsWindowEnabled(hOwner));
	CHECK_FALSE(Dialog.IsOpen());
	CHECK_FALSE(Fixture.Bool("cards/multi_selection_enabled"));

	nKey = VK_RETURN;
	::SetTimer(hOwner, 1, 10, nullptr);
	CHECK(Dialog.RunModal(module(), hOwner));
	CHECK(::IsWindowEnabled(hOwner));
	CHECK(Fixture.Bool("cards/multi_selection_enabled"));
	CHECK(Fixture.Applied == 1);
	CHECK_FALSE(Watchdog.Fired());
}

TEST_CASE("PAR2-SETTINGS modal run blocks every other window of the thread and restores them",
	"[par2-settings]")
{
	C_SETTINGS_FIXTURE Fixture;
	TestWindow Other(pynote::harness::TestWindowOptions{ L"par2 other window", 300, 200, true });
	TestWindow Disabled(pynote::harness::TestWindowOptions{ L"par2 disabled window", 300, 200, true });
	::EnableWindow(Disabled.hwnd(), FALSE);
	const HWND hOwner = Fixture.Parent().hwnd();

	S_AT_DESTROY AtDestroy{ Other.hwnd(), hOwner, false, false, false };

	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
	bool bOtherDisabled = false;
	bool bOwnerDisabled = false;
	bool bDialogEnabled = false;
	CHECK_FALSE(run_modal(Dialog, Fixture, { [&]() {
		bOtherDisabled = !::IsWindowEnabled(Other.hwnd());
		bOwnerDisabled = !::IsWindowEnabled(hOwner);
		bDialogEnabled = ::IsWindowEnabled(Dialog.Hwnd()) != FALSE;
		REQUIRE(::SetWindowSubclass(Dialog.Hwnd(), enabled_at_destroy, 7, reinterpret_cast<DWORD_PTR>(&AtDestroy)));
		::PostMessageW(Dialog.Hwnd(), WM_CLOSE, 0, 0);
	} }));
	CHECK(bOtherDisabled);
	CHECK(bOwnerDisabled);
	CHECK(bDialogEnabled);
	// 대화상자가 없어지기 전에 되살아나 있어야 활성화가 소유 창으로 돌아간다.
	REQUIRE(AtDestroy.bSeen);
	CHECK(AtDestroy.bOther);
	CHECK(AtDestroy.bOwner);
	CHECK(::IsWindowEnabled(Other.hwnd()));
	CHECK_FALSE(::IsWindowEnabled(Disabled.hwnd()));
}

TEST_CASE("PAR2-SETTINGS modifier keys keep escape and enter from closing", "[par2-settings]")
{
	C_SETTINGS_FIXTURE Fixture;
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
	const auto press = [&Dialog](E_CONTROL _eControl, std::initializer_list<int> _Keys, WPARAM _nKey) {
		::SetFocus(Dialog.Control(_eControl));
		hold_keys(_Keys);
		::PostMessageW(Dialog.Control(_eControl), WM_KEYDOWN, _nKey, 1);
	};
	std::size_t nDone = 0;
	CHECK_FALSE(run_modal(Dialog, Fixture, {
		[&]() { set_checked(Dialog, true); press(E_CONTROL::FontSize, { VK_SHIFT }, VK_ESCAPE); },
		[&]() { press(E_CONTROL::FontSize, { VK_CONTROL }, VK_ESCAPE); },
		[&]() { press(E_CONTROL::MultiSelection, { VK_CONTROL, VK_SHIFT }, VK_ESCAPE); },
		[&]() { press(E_CONTROL::FontSize, { VK_SHIFT }, VK_RETURN); },
		[&]() { press(E_CONTROL::MultiSelection, { VK_CONTROL }, VK_RETURN); },
		// 단추에 초점이 있는 Enter 는 수식키가 있어도 그 단추를 누른다.
		[&]() { press(E_CONTROL::Cancel, { VK_SHIFT }, VK_RETURN); },
	}, &nDone));
	CHECK(nDone == 6);
	CHECK(Fixture.Applied == 0);
	CHECK_FALSE(Fixture.Bool("cards/multi_selection_enabled"));
}

TEST_CASE("PAR2-SETTINGS typed text completes inline like the original combos", "[par2-settings]")
{
	C_SETTINGS_FIXTURE Fixture;
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
	open(Dialog, Fixture);
	const HWND hZone = combo_edit(Dialog, E_CONTROL::TimeZone);
	const HWND hFamily = combo_edit(Dialog, E_CONTROL::FontFamily);
	const HWND hFormat = combo_edit(Dialog, E_CONTROL::TimeFormat);
	using S = std::pair<DWORD, DWORD>;

	// 친 글자는 그대로 두고 뒤를 항목의 글자로 채워 선택한다.
	retype(hZone, L"u");
	CHECK(control_text(hZone) == L"uTC");
	CHECK(selection(hZone) == S{ 1, 3 });
	// Backspace 와 Delete 는 선택만 지우고 다시 채우지 않는다.
	::SendMessageW(hZone, WM_CHAR, L'\b', 1);
	CHECK(control_text(hZone) == L"u");
	::SendMessageW(hZone, WM_CHAR, L'\b', 1);
	CHECK(control_text(hZone).empty());
	retype(hZone, L"u");
	::SendMessageW(hZone, WM_KEYDOWN, VK_DELETE, 1);
	CHECK(control_text(hZone) == L"u");

	retype(hZone, L"ASIA");
	CHECK(control_text(hZone) == L"ASIA/Seoul");
	CHECK(selection(hZone) == S{ 4, 10 });
	retype(hZone, L"ux");
	CHECK(control_text(hZone) == L"ux");
	retype(hZone, L" u");
	CHECK(control_text(hZone) == L" u");

	// 가운데에 친 글자: 글 전체가 항목의 앞부분이 되면 캐럿 뒤를 항목으로 채운다.
	const auto insert = [hZone](const wchar_t* _pszText, int _nCaret, wchar_t _ch) {
		::SetWindowTextW(hZone, _pszText);
		::SendMessageW(hZone, EM_SETSEL, _nCaret, _nCaret);
		::SendMessageW(hZone, WM_CHAR, _ch, 1);
		return(control_text(hZone));
	};
	CHECK(insert(L"Aia", 1, L's') == L"Asia/Seoul");
	CHECK(selection(hZone) == S{ 2, 10 });
	CHECK(insert(L"ystem", 0, L's') == L"system");
	CHECK(selection(hZone) == S{ 1, 6 });
	CHECK(insert(L"syem", 2, L's') == L"sysem");

	retype(hZone, L"asia");
	CHECK(control_text(hZone) == L"asia/Seoul");
	retype(hFamily, L"cons");
	CHECK(control_text(hFamily) == L"consolas");
	retype(hFormat, L"yyyy");
	CHECK(control_text(hFormat) == L"yyyy-MM-dd HH:mm");
	retype(hFormat, L"yyyy-MM-dd HH:mm:");
	CHECK(control_text(hFormat) == L"yyyy-MM-dd HH:mm:ss");
	retype(hFormat, L"yyyy년");
	CHECK(control_text(hFormat) == L"yyyy년 M월 d일 AP h:mm");

	// 초점을 떠나면 대소문자만 다른 글은 항목 표기가 된다.
	::SetFocus(hZone);
	retype(hZone, L"asia");
	::SetFocus(Dialog.Control(E_CONTROL::FontSize));
	CHECK(control_text(hZone) == L"Asia/Seoul");

	// 저장값은 원본과 같다.
	retype(hZone, L"u");
	retype(hFamily, L"cons");
	retype(hFormat, L"yyyy");
	REQUIRE(Dialog.Apply());
	CHECK(Fixture.Text("display/timezone") == L"UTC");
	CHECK(Fixture.Text("editor/font_family") == L"Consolas");
	CHECK(Fixture.Text("display/time_format") == L"yyyy-MM-dd HH:mm");
}

TEST_CASE("PAR2-SETTINGS Enter accepts a pending completion before it saves", "[par2-settings]")
{
	C_SETTINGS_FIXTURE Fixture;
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
	std::wstring sAfterFirst;
	std::pair<DWORD, DWORD> SelectionAfterFirst{};
	std::size_t nDone = 0;
	const auto enter = [&Dialog]() {
		const HWND hZone = combo_edit(Dialog, E_CONTROL::TimeZone);
		::PostMessageW(hZone, WM_KEYDOWN, VK_RETURN, 1);
	};
	CHECK(run_modal(Dialog, Fixture, {
		[&]() {
			const HWND hZone = combo_edit(Dialog, E_CONTROL::TimeZone);
			::SetFocus(hZone);
			retype(hZone, L"u");
			enter();
		},
		[&]() {
			const HWND hZone = combo_edit(Dialog, E_CONTROL::TimeZone);
			sAfterFirst = control_text(hZone);
			SelectionAfterFirst = selection(hZone);
			enter();
		},
	}, &nDone));
	CHECK(nDone == 2);
	CHECK(sAfterFirst == L"UTC");
	CHECK(SelectionAfterFirst == std::pair<DWORD, DWORD>{ 3, 3 });
	CHECK(Fixture.Applied == 1);
	CHECK(Fixture.Text("display/timezone") == L"UTC");
}

TEST_CASE("PAR2-SETTINGS a composing input method is not completed until it commits", "[par2-settings]")
{
	C_SETTINGS_FIXTURE Fixture;
	bool bComposing = true;
	auto Ports = Fixture.Ports();
	Ports.IsComposing = [&bComposing](HWND) { return(bComposing); };
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Ports);
	open(Dialog, Fixture);
	const HWND hZone = combo_edit(Dialog, E_CONTROL::TimeZone);
	retype(hZone, L"u");
	CHECK(control_text(hZone) == L"u");
	::SendMessageW(hZone, WM_IME_COMPOSITION, 0, GCS_RESULTSTR);
	pynote::harness::drain_messages();
	CHECK(control_text(hZone) == L"u");

	bComposing = false;
	::SendMessageW(hZone, WM_IME_COMPOSITION, 0, GCS_RESULTSTR);
	pynote::harness::drain_messages();
	CHECK(control_text(hZone) == L"uTC");
	// 뒤따르는 확정 알림이 걸어 둔 선택을 풀지 않는다.
	::SendMessageW(hZone, WM_IME_COMPOSITION, 0, GCS_RESULTSTR);
	pynote::harness::drain_messages();
	CHECK(selection(hZone) == std::pair<DWORD, DWORD>{ 1, 3 });
}

TEST_CASE("PAR2-SETTINGS control backspace leaves no control character in the text fields",
	"[par2-settings]")
{
	C_SETTINGS_FIXTURE Fixture;
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
	open(Dialog, Fixture);
	const HWND hEdits[] = { combo_edit(Dialog, E_CONTROL::TimeFormat), combo_edit(Dialog, E_CONTROL::TimeZone),
		combo_edit(Dialog, E_CONTROL::FontFamily), Dialog.Control(E_CONTROL::BackupLocation) };
	for (const HWND hEdit : hEdits)
	{
		::SetWindowTextW(hEdit, L"abc def");
		::SendMessageW(hEdit, EM_SETSEL, 7, 7);
		::SendMessageW(hEdit, WM_CHAR, 0x7f, 1);
		CHECK(control_text(hEdit) == L"abc def");
	}
}

TEST_CASE("PAR2-SETTINGS stepping follows the original spin boxes", "[par2-settings]")
{
	C_SETTINGS_FIXTURE Fixture;
	const std::wstring sPreview = std::to_wstring(Fixture.Policy().nPreviewLines);
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
	open(Dialog, Fixture);
	const HWND hSize = Dialog.Control(E_CONTROL::FontSize);
	const auto key = [](HWND _hWnd, WPARAM _nKey) { ::SendMessageW(_hWnd, WM_KEYDOWN, _nKey, 1); };
	BYTE Saved[256]{};
	REQUIRE(::GetKeyboardState(Saved));

	// 덜 친 글에서는 되돌리기만 한다.
	retype(hSize, L"5");
	key(hSize, VK_UP);
	CHECK(control_text(hSize) == L"11");
	CHECK(selection(hSize) == std::pair<DWORD, DWORD>{ 0, 2 });
	const HWND hPreview = Dialog.Control(E_CONTROL::PreviewLines);
	::SendMessageW(hPreview, EM_SETSEL, 0, -1);
	::SendMessageW(hPreview, WM_CHAR, L'\b', 1);
	REQUIRE(control_text(hPreview).empty());
	key(hPreview, VK_UP);
	CHECK(control_text(hPreview) == sPreview);

	hold_keys({ VK_CONTROL });
	key(hSize, VK_UP);
	CHECK(control_text(hSize) == L"21");
	key(hSize, VK_DOWN);
	CHECK(control_text(hSize) == L"11");
	// PageUp 은 Ctrl 을 눌러도 10단계다.
	key(hSize, VK_PRIOR);
	CHECK(control_text(hSize) == L"21");

	// Ctrl 을 누른 채 위 단추.
	const HWND hSpin = ::GetWindow(hSize, GW_HWNDNEXT);
	NMUPDOWN Delta{};
	Delta.hdr.hwndFrom = hSpin;
	Delta.hdr.code = UDN_DELTAPOS;
	Delta.iDelta = 1;
	::SendMessageW(Dialog.Hwnd(), WM_NOTIFY, 0, reinterpret_cast<LPARAM>(&Delta));
	CHECK(control_text(hSize) == L"31");
	REQUIRE(::SetKeyboardState(Saved));

	// 단추를 누르고 있어도 가속하지 않는다.
	int nSpins = 0;
	for (HWND hChild = ::GetWindow(Dialog.Hwnd(), GW_CHILD); hChild; hChild = ::GetWindow(hChild, GW_HWNDNEXT))
	{
		wchar_t Class[32]{};
		::GetClassNameW(hChild, Class, 32);
		if (::_wcsicmp(Class, UPDOWN_CLASSW) != 0) { continue; }
		++nSpins;
		UDACCEL Accel[4]{};
		CHECK(::SendMessageW(hChild, UDM_GETACCEL, 4, reinterpret_cast<LPARAM>(Accel)) == 1);
		CHECK(Accel[0].nSec == 0);
		CHECK(Accel[0].nInc == 1);
	}
	CHECK(nSpins == 6);
}

TEST_CASE("PAR2-SETTINGS the folder picker can start in the stored folder", "[par2-settings]")
{
	const HRESULT hCom = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	for (const wchar_t* pszPath : { L"C:/Windows", L"C:\\Windows" })
	{
		IShellItem* pItem = nullptr;
		CHECK(SUCCEEDED(shell::CreateFolderItem(pszPath, &pItem)));
		if (pItem) { pItem->Release(); }
	}
	if (SUCCEEDED(hCom)) { ::CoUninitialize(); }
}

TEST_CASE("PAR2-SETTINGS dialog stays inside the work area of a partly hidden owner", "[par2-settings]")
{
	C_SETTINGS_FIXTURE Fixture;
	const HWND hOwner = Fixture.Parent().hwnd();
	MONITORINFO Monitor{};
	Monitor.cbSize = sizeof(Monitor);
	REQUIRE(::GetMonitorInfoW(::MonitorFromWindow(hOwner, MONITOR_DEFAULTTOPRIMARY), &Monitor));
	const POINT Places[] = { { Monitor.rcWork.left - 600, Monitor.rcWork.top - 400 },
		{ Monitor.rcWork.right - 100, Monitor.rcWork.bottom - 100 } };
	for (const POINT& Place : Places)
	{
		REQUIRE(::SetWindowPos(hOwner, nullptr, Place.x, Place.y, 0, 0,
			SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE));
		C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
		open(Dialog, Fixture);
		RECT Window{};
		::GetWindowRect(Dialog.Hwnd(), &Window);
		MONITORINFO Shown{};
		Shown.cbSize = sizeof(Shown);
		REQUIRE(::GetMonitorInfoW(::MonitorFromWindow(hOwner, MONITOR_DEFAULTTONEAREST), &Shown));
		CHECK(Window.left >= Shown.rcWork.left);
		CHECK(Window.top >= Shown.rcWork.top);
		CHECK(Window.right <= Shown.rcWork.right);
		CHECK(Window.bottom <= Shown.rcWork.bottom);
	}
}

TEST_CASE("PAR2-SETTINGS installed fonts and the default family come from the system", "[par2-settings][WTL-CAP-FI-109]")
{
	C_SETTINGS_FIXTURE Fixture;
	auto Ports = Fixture.Ports();
	Ports.ListFontFamilies = nullptr;
	Ports.DefaultFontFamily = nullptr;
	{
		C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Ports);
		open(Dialog, Fixture);
		const HWND hCombo = Dialog.Control(E_CONTROL::FontFamily);
		const auto nCount = ::SendMessageW(hCombo, CB_GETCOUNT, 0, 0);
		REQUIRE(nCount > 10);
		std::vector<std::wstring> Items;
		for (LRESULT i = 0; i < nCount; ++i)
		{
			wchar_t Buffer[128]{};
			::SendMessageW(hCombo, CB_GETLBTEXT, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(Buffer));
			Items.emplace_back(Buffer);
			CHECK(Buffer[0] != L'@');
		}
		CHECK(std::find(Items.begin(), Items.end(), L"Arial") != Items.end());
		NONCLIENTMETRICSW Metrics{};
		Metrics.cbSize = sizeof(Metrics);
		REQUIRE(::SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(Metrics), &Metrics, 0,
			::GetDpiForWindow(Dialog.Hwnd())));
		CHECK(::_wcsicmp(text_of(Dialog, E_CONTROL::FontFamily).c_str(), Metrics.lfMessageFont.lfFaceName) == 0);
	}
	REQUIRE(Fixture.Settings().SetString("editor/font_family", L"arial"));
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Ports);
	open(Dialog, Fixture);
	CHECK(text_of(Dialog, E_CONTROL::FontFamily) == L"Arial");
}

TEST_CASE("PAR2-SETTINGS a settings file that cannot be written keeps the dialog open", "[par2-settings]")
{
	C_SETTINGS_FIXTURE Fixture;
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
	open(Dialog, Fixture);
	const std::string sRow = Fixture.PolicyRow();
	set_text(Dialog, E_CONTROL::PreviewLines, L"9");
	// 공유 없이 열어 두면 원자 교체가 실패한다.
	const HANDLE hHeld = ::CreateFileW(Fixture.AppData().IniPath().c_str(), GENERIC_READ, 0, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	REQUIRE(hHeld != INVALID_HANDLE_VALUE);
	CHECK_FALSE(Dialog.Apply());
	::CloseHandle(hHeld);
	CHECK(Dialog.IsOpen());
	CHECK(Fixture.Applied == 0);
	// 정책은 이미 저장됐고 장치 파일만 쓰지 못했다.
	CHECK(Fixture.PolicyRow() != sRow);
	CHECK(Fixture.Policy().nPreviewLines == 9);
	REQUIRE(Fixture.Errors.size() == 1);
	const std::wstring sPrefix = L"설정을 저장하지 못했습니다. ";
	CHECK(Fixture.Errors[0].compare(0, sPrefix.size(), sPrefix) == 0);
	CHECK(Fixture.Errors[0].size() > sPrefix.size());
}

TEST_CASE("PAR2-SETTINGS a locked database keeps the dialog open and tells why", "[par2-settings]")
{
	C_SETTINGS_FIXTURE Fixture;
	const std::string sRow = Fixture.PolicyRow();
	sqlite3* pHolder = nullptr;
	REQUIRE(::sqlite3_open(Fixture.DatabasePath().string().c_str(), &pHolder) == SQLITE_OK);
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Fixture.Ports());
	open(Dialog, Fixture);
	set_text(Dialog, E_CONTROL::PreviewLines, L"9");
	REQUIRE(::sqlite3_exec(pHolder, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
	CHECK_FALSE(Dialog.Apply());
	REQUIRE(::sqlite3_exec(pHolder, "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK);
	::sqlite3_close(pHolder);
	CHECK(Dialog.IsOpen());
	CHECK(Fixture.Applied == 0);
	CHECK(Fixture.PolicyRow() == sRow);
	REQUIRE(Fixture.Errors.size() == 1);
	CHECK(Fixture.Errors[0].find(L"데이터 정책을 저장하지 못했습니다. ") == 0);
	CHECK(Fixture.Errors[0].find(L"locked") != std::wstring::npos);
	REQUIRE(Dialog.Apply());
	CHECK(Fixture.Policy().nPreviewLines == 9);
}
