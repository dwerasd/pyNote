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
#include <sqlite3/sqlite3.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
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
}

TEST_CASE("PLAN-W3-0008 settings dialog saves and cancels the option",
	"[par2-settings][PLAN-W3-0008]")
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

TEST_CASE("PLAN-W3-0012 both multi selection entry points are actually reachable",
	"[par2-settings][PLAN-W3-0012]")
{
	C_SETTINGS_FIXTURE Fixture;
	const HMENU hMenu = shell::CreateRuntimeMenu();
	REQUIRE(hMenu);
	CHECK(::GetMenuState(hMenu, IDM_MULTI_SELECTION, MF_BYCOMMAND) != static_cast<UINT>(-1));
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
	"[par2-settings][PLAN-W3-0029]")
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
	"[par2-settings]")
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

TEST_CASE("PAR2-SETTINGS steps clamp and stored values outside the range are bounded", "[par2-settings]")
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
	"[par2-settings]")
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
		// 설치되지 않은 글꼴은 첫 항목을 보이되 손대지 않으면 값을 지킨다.
		CHECK(text_of(Dialog, E_CONTROL::FontFamily) == L"Arial");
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
	C_SETTINGS_DIALOG Dialog(Fixture.Settings(), Ports);
	open(Dialog, Fixture);
	set_text(Dialog, E_CONTROL::TimeZone, L"UTC");
	CHECK_FALSE(Dialog.Apply());
	CHECK(Dialog.IsOpen());
	CHECK(Fixture.Applied == 0);
	CHECK(Fixture.Errors.size() == 2);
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

	::SetTimer(hOwner, 1, 10, nullptr);
	CHECK_FALSE(Dialog.RunModal(module(), hOwner));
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
}
