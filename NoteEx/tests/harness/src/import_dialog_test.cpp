#include <catch_amalgamated.hpp>

#include "CImportDialog.h"
#include "pynote/harness/win32_harness.h"

// windows.h 의 CreateEvent 매크로가 repositories.h 의 멤버 이름을 바꾸기 전에 걷는다 -
// 같은 바이너리 안의 다른 TU 와 같은 순서 계약이다.
#ifdef CreateEvent
#undef CreateEvent
#endif

#include "pynote/core/application/card_service.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/migration_runner.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/platform/win32_import_support.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#pragma comment(lib, "NoteExCore")

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace platform = pynote::platform;
	namespace storage = pynote::core::storage;
	using pynote::harness::TestWindow;
	using pynote::harness::TestWindowOptions;
	using pynote::harness::wait_until;

	constexpr int ID_BROWSE = 4102;

	std::string u8s(const char8_t* _pszText) { return std::string(reinterpret_cast<const char*>(_pszText)); }
	HINSTANCE module() { return(::GetModuleHandleW(nullptr)); }

	std::wstring window_text(HWND _hWnd)
	{
		std::wstring sText(512, L'\0');
		sText.resize(static_cast<std::size_t>(::GetWindowTextW(_hWnd, sText.data(), 512)));
		return(sText);
	}

	class C_TEMP_DIR
	{
	public:
		explicit C_TEMP_DIR(const std::string& _sName)
			: m_Path(std::filesystem::temp_directory_path() /
				("NoteEx-import-" + _sName + "-" + std::to_string(::GetCurrentProcessId())))
		{
			std::filesystem::remove_all(m_Path);
			std::filesystem::create_directories(m_Path);
		}
		~C_TEMP_DIR() { std::error_code Error; std::filesystem::remove_all(m_Path, Error); }
		std::filesystem::path Child(const std::wstring& _sName) const { return(m_Path / _sName); }
		std::filesystem::path File(const std::wstring& _sName, const std::string& _sBytes) const
		{
			const std::filesystem::path Path = this->Child(_sName);
			std::ofstream Output(Path, std::ios::binary | std::ios::trunc);
			Output << _sBytes;
			REQUIRE(Output.good());
			return(Path);
		}

	private:
		std::filesystem::path m_Path;
	};

	struct S_PORT_LOG
	{
		std::vector<HWND> Picks;
		std::vector<std::pair<std::wstring, std::wstring>> Warnings;
		std::vector<std::optional<std::wstring>> Answers;

		S_IMPORT_DIALOG_PORTS Ports()
		{
			S_IMPORT_DIALOG_PORTS Ports;
			Ports.PickFile = [this](HWND _hOwner) -> std::optional<std::wstring>
			{
				Picks.push_back(_hOwner);
				if (Answers.empty()) { return(std::nullopt); }
				const auto Answer = Answers.front();
				Answers.erase(Answers.begin());
				return(Answer);
			};
			Ports.ReportWarning = [this](HWND, const std::wstring& _sTitle, const std::wstring& _sMessage)
			{
				Warnings.push_back({ _sTitle, _sMessage });
			};
			return(Ports);
		}
	};

	const std::pair<std::wstring, std::wstring> CHOOSE_WARNING{ L"가져오기", L"가져올 파일을 선택해 주세요." };

	void click(HWND _hDialog, int _nId)
	{
		::SendMessageW(::GetDlgItem(_hDialog, _nId), BM_CLICK, 0, 0);
	}

	// 대화 상자 관리자의 키 해석(Enter·Esc·Tab)을 자기 창에 메시지로 넣어 확인한다.
	bool press(HWND _hDialog, WPARAM _Key)
	{
		HWND hFocus = ::GetFocus();
		if (!hFocus || !::IsChild(_hDialog, hFocus)) { hFocus = _hDialog; }
		MSG Message{};
		Message.hwnd = hFocus;
		Message.message = WM_KEYDOWN;
		Message.wParam = _Key;
		Message.lParam = 1;
		return(::IsDialogMessageW(_hDialog, &Message) != FALSE);
	}

	HWND find_import_dialog()
	{
		HWND hFound = nullptr;
		::EnumThreadWindows(::GetCurrentThreadId(), [](HWND _hWnd, LPARAM _lParam) -> BOOL
		{
			wchar_t szClass[16]{};
			::GetClassNameW(_hWnd, szClass, 16);
			if (std::wstring(szClass) == L"#32770" && window_text(_hWnd) == L"파일 가져오기")
			{
				*reinterpret_cast<HWND*>(_lParam) = _hWnd;
				return(FALSE);
			}
			return(TRUE);
		}, reinterpret_cast<LPARAM>(&hFound));
		return(hFound);
	}

	std::vector<std::wstring> child_texts(HWND _hDialog)
	{
		std::vector<std::wstring> Texts;
		for (HWND hChild = ::GetWindow(_hDialog, GW_CHILD); hChild; hChild = ::GetWindow(hChild, GW_HWNDNEXT))
		{
			Texts.push_back(window_text(hChild));
		}
		return(Texts);
	}

	// ---- 작업 스레드 호스트 시험용 -------------------------------------------------
	class C_IMPORT_FIXTURE
	{
	public:
		explicit C_IMPORT_FIXTURE(const std::string& _sName)
			: Temp("host-" + _sName), m_Repositories(m_Database),
			  m_Pipeline(m_Parser, [](std::span<const std::uint8_t> _Bytes)
				  { return platform::DecodeWindowsCodePage(_Bytes, 949); }),
			  m_Service(m_Database, m_Repositories, m_Parser, []() { return(std::int64_t{ 10 }); },
				  [this]() { return("id-" + std::to_string(m_nId++)); })
		{
			const std::u8string sDatabase = Temp.Child(L"import.db").u8string();
			const std::string sPath(reinterpret_cast<const char*>(sDatabase.data()), sDatabase.size());
			REQUIRE(m_Database.Open(sPath));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, sPath);
			REQUIRE(Runner.Run(m_Database) == storage::E_MIGRATE_RESULT::Ok);
			domain::S_DOCUMENT Document;
			Document.sId = "document-1";
			Document.sTitle = "host";
			Document.nCreatedAtUs = 1;
			Document.nUpdatedAtUs = 1;
			REQUIRE(m_Repositories.CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
		}

		std::string Utf8File(const std::wstring& _sName, const std::string& _sBytes)
		{
			const std::u8string sPath = Temp.File(_sName, _sBytes).u8string();
			return std::string(reinterpret_cast<const char*>(sPath.data()), sPath.size());
		}

		std::unique_ptr<app::C_IMPORT_CONTROLLER> Controller(const C_IMPORT_WORKER_HOST& _Host)
		{
			app::S_IMPORT_CONTROLLER_PORTS Ports;
			Ports.Reader = [this](const std::string& _sPath, std::size_t _nMaximum,
				std::vector<std::uint8_t>* _pOut, std::string* _psError)
			{
				ReaderThread = ::GetCurrentThreadId();
				if (Entered)
				{
					::SetEvent(Entered);
					::WaitForSingleObject(Release, 5000);
				}
				const bool bResult = platform::ReadFileBounded(_sPath, _nMaximum, _pOut, _psError);
				ReaderDone = true;
				return(bResult);
			};
			Ports.Creator = app::MakeImportCardsCreator(m_Service, m_Database, m_Parser);
			Ports.CompletionRouter = [this](const std::string&, const std::vector<domain::S_CARD>& _Cards)
			{
				CompletionThread = ::GetCurrentThreadId();
				Completed.push_back(_Cards.front().sBody);
				if (ThrowOnCompletion) { ThrowOnCompletion = false; throw std::runtime_error("router"); }
			};
			Ports.FailureRouter = [this](const std::string&, const std::string& _sMessage)
			{
				FailureThread = ::GetCurrentThreadId();
				Failures.push_back(_sMessage);
			};
			Ports.TaskRunner = _Host.TaskRunner();
			Ports.OwnerPoster = _Host.OwnerPoster();
			Ports.Log = [this](app::E_IMPORT_LOG_LEVEL _eLevel, const std::string& _sMessage)
			{
				if (_eLevel == app::E_IMPORT_LOG_LEVEL::Warning) { Warnings.push_back(_sMessage); }
			};
			auto pController = std::make_unique<app::C_IMPORT_CONTROLLER>(m_Pipeline, std::move(Ports));
			pController->SetImportedSink([this](const std::vector<domain::S_CARD>&) { ++Imported; });
			return(pController);
		}

		std::size_t CardCount()
		{
			std::vector<domain::S_CARD> Cards;
			REQUIRE(m_Repositories.ListCards("document-1", &Cards) == storage::E_REPO_RESULT::Ok);
			return(Cards.size());
		}

		void Gate()
		{
			Entered = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
			Release = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
			REQUIRE(Entered != nullptr);
			REQUIRE(Release != nullptr);
		}

		~C_IMPORT_FIXTURE()
		{
			m_Database.Close();
			if (Entered) { ::CloseHandle(Entered); ::CloseHandle(Release); }
		}

		C_TEMP_DIR Temp;
		std::atomic<DWORD> ReaderThread{ 0 };
		std::atomic<bool> ReaderDone{ false };
		DWORD CompletionThread{ 0 };
		DWORD FailureThread{ 0 };
		std::vector<std::string> Completed;
		std::vector<std::string> Failures;
		std::vector<std::string> Warnings;
		int Imported{ 0 };
		bool ThrowOnCompletion{ false };
		HANDLE Entered{ nullptr };
		HANDLE Release{ nullptr };

	private:
		storage::C_DATABASE m_Database;
		storage::C_REPOSITORIES m_Repositories;
		domain::C_PARAGRAPH_PARSER m_Parser;
		app::C_IMPORT_PIPELINE m_Pipeline;
		app::C_CARD_SERVICE m_Service;
		int m_nId{ 0 };
	};
}

TEST_CASE("IMPORT-DLG initial layout matches the original fields and defaults", "[import][harness][win32]")
{
	TestWindow Owner(TestWindowOptions{ L"import owner", 600, 400, true });
	S_PORT_LOG Log;
	C_IMPORT_DIALOG Dialog(Log.Ports());
	REQUIRE(Dialog.Open(module(), Owner.hwnd()));
	const HWND hDialog = Dialog.Hwnd();

	REQUIRE(window_text(hDialog) == L"파일 가져오기");
	REQUIRE(::GetWindow(hDialog, GW_OWNER) == Owner.hwnd());
	// 만든 순서(=탭 순서): 안내 -> 경로 -> 파일 선택 -> OK -> Cancel.
	REQUIRE(child_texts(hDialog) == std::vector<std::wstring>{
		L"가져올 파일을 선택해 주세요.", L"", L"파일 선택…", L"OK", L"Cancel" });
	REQUIRE((::GetWindowLongPtrW(Dialog.PathHwnd(), GWL_STYLE) & ES_READONLY) != 0);
	REQUIRE(::IsWindowEnabled(::GetDlgItem(hDialog, IDOK)));
	REQUIRE(::IsWindowEnabled(Dialog.BrowseHwnd()));
	REQUIRE_FALSE(Dialog.SelectedPath().has_value());
	REQUIRE(::GetFocus() == Dialog.PathHwnd());
	REQUIRE(LOWORD(::SendMessageW(hDialog, DM_GETDEFID, 0, 0)) == IDOK);
	RECT OwnerFrame{};
	RECT Frame{};
	::GetWindowRect(Owner.hwnd(), &OwnerFrame);
	::GetWindowRect(hDialog, &Frame);
	REQUIRE(std::abs((Frame.left + Frame.right) - (OwnerFrame.left + OwnerFrame.right)) <= 1);
	REQUIRE(Log.Warnings.empty());
}

TEST_CASE("IMPORT-DLG stays inside the work area when the owner is partly off screen", "[import][harness][win32]")
{
	const bool bRightBottom = GENERATE(true, false);
	TestWindow Owner(TestWindowOptions{ L"import owner", 600, 400, true });
	// 모든 화면의 바깥 모서리에 걸쳐 소유자 가운데가 화면 밖이 되게 놓는다.
	const int nLeft = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
	const int nTop = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
	const int nX = bRightBottom ? nLeft + ::GetSystemMetrics(SM_CXVIRTUALSCREEN) - 40 : nLeft - 560;
	const int nY = bRightBottom ? nTop + ::GetSystemMetrics(SM_CYVIRTUALSCREEN) - 40 : nTop - 360;
	REQUIRE(::SetWindowPos(Owner.hwnd(), nullptr, nX, nY, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE));
	S_PORT_LOG Log;
	C_IMPORT_DIALOG Dialog(Log.Ports());
	REQUIRE(Dialog.Open(module(), Owner.hwnd()));
	MONITORINFO Monitor{};
	Monitor.cbSize = sizeof(Monitor);
	REQUIRE(::GetMonitorInfoW(::MonitorFromWindow(Owner.hwnd(), MONITOR_DEFAULTTONEAREST), &Monitor));
	RECT Frame{};
	REQUIRE(::GetWindowRect(Dialog.Hwnd(), &Frame));
	CAPTURE(Frame.left, Frame.top, Frame.right, Frame.bottom, Monitor.rcWork.left, Monitor.rcWork.top,
		Monitor.rcWork.right, Monitor.rcWork.bottom);
	REQUIRE(Frame.left >= Monitor.rcWork.left);
	REQUIRE(Frame.top >= Monitor.rcWork.top);
	REQUIRE(Frame.right <= Monitor.rcWork.right);
	REQUIRE(Frame.bottom <= Monitor.rcWork.bottom);
}

TEST_CASE("IMPORT-DLG closing returns keyboard focus to the owner child that had it", "[import][harness][win32]")
{
	C_TEMP_DIR Temp("focus");
	const std::filesystem::path File = Temp.File(L"note.txt", "body");
	TestWindow Owner(TestWindowOptions{ L"import owner", 600, 400, true });
	const auto child = [&]()
	{
		return(::CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE, 0, 0, 100, 20, Owner.hwnd(),
			nullptr, module(), nullptr));
	};
	const HWND hEditor = child();
	const HWND hOther = child();
	REQUIRE(hEditor != nullptr);
	REQUIRE(hOther != nullptr);
	S_PORT_LOG Log;
	C_IMPORT_DIALOG Dialog(Log.Ports());
	const auto open_from_editor = [&]()
	{
		::SetFocus(hEditor);
		REQUIRE(::GetFocus() == hEditor);
		REQUIRE(Dialog.Open(module(), Owner.hwnd()));
		REQUIRE(::GetFocus() == Dialog.PathHwnd());
	};

	open_from_editor();
	click(Dialog.Hwnd(), IDCANCEL);
	REQUIRE(::GetFocus() == hEditor);

	open_from_editor();
	REQUIRE(press(Dialog.Hwnd(), VK_ESCAPE));
	REQUIRE(::GetFocus() == hEditor);

	open_from_editor();
	::SendMessageW(Dialog.Hwnd(), WM_CLOSE, 0, 0);
	REQUIRE(::GetFocus() == hEditor);

	open_from_editor();
	Log.Answers = { File.generic_wstring() };
	click(Dialog.Hwnd(), ID_BROWSE);
	click(Dialog.Hwnd(), IDOK);
	REQUIRE(Dialog.Accepted());
	REQUIRE(::GetFocus() == hEditor);

	// 닫히는 동안 소유자 쪽이 다른 곳으로 포커스를 옮기면 그대로 둔다.
	open_from_editor();
	Owner.set_handler([&](UINT _uMessage, WPARAM, LPARAM, LRESULT& _Result)
	{
		if (_uMessage != WM_SETFOCUS) { return false; }
		::SetFocus(hOther);
		_Result = 0;
		return true;
	});
	click(Dialog.Hwnd(), IDCANCEL);
	REQUIRE(::GetFocus() == hOther);
	Owner.set_handler({});

	// 기억해 둔 창이 사라졌으면 아무것도 되돌리지 않는다.
	open_from_editor();
	REQUIRE(::DestroyWindow(hEditor));
	click(Dialog.Hwnd(), IDCANCEL);
	REQUIRE(::GetFocus() == Owner.hwnd());
}

TEST_CASE("IMPORT-DLG ok requires an existing regular file and browse keeps the last path", "[import][harness][win32]")
{
	C_TEMP_DIR Temp("dialog");
	const std::filesystem::path File = Temp.File(L"note.txt", "body");
	TestWindow Owner;
	S_PORT_LOG Log;
	C_IMPORT_DIALOG Dialog(Log.Ports());
	REQUIRE(Dialog.Open(module(), Owner.hwnd()));
	const HWND hDialog = Dialog.Hwnd();

	click(hDialog, IDOK);
	REQUIRE(Log.Warnings == std::vector{ CHOOSE_WARNING });
	REQUIRE(Dialog.IsOpen());

	Log.Answers = { Temp.Child(L"").wstring(), std::nullopt, std::wstring() };
	click(hDialog, ID_BROWSE);
	REQUIRE(Log.Picks == std::vector<HWND>{ hDialog });
	REQUIRE(window_text(Dialog.PathHwnd()) == Temp.Child(L"").wstring());
	// 취소(값 없음·빈 문자열)는 이전 경로를 그대로 둔다.
	click(hDialog, ID_BROWSE);
	click(hDialog, ID_BROWSE);
	REQUIRE(window_text(Dialog.PathHwnd()) == Temp.Child(L"").wstring());
	click(hDialog, IDOK);
	REQUIRE(Log.Warnings.size() == 2);
	REQUIRE(Dialog.IsOpen());

	Log.Answers = { Temp.Child(L"missing.txt").wstring() };
	click(hDialog, ID_BROWSE);
	click(hDialog, IDOK);
	REQUIRE(Log.Warnings.size() == 3);
	REQUIRE(Dialog.IsOpen());
	REQUIRE_FALSE(Dialog.Accepted());

	Log.Answers = { File.generic_wstring() };
	click(hDialog, ID_BROWSE);
	click(hDialog, IDOK);
	REQUIRE(Log.Warnings.size() == 3);
	REQUIRE_FALSE(Dialog.IsOpen());
	REQUIRE(Dialog.Accepted());
	REQUIRE(Dialog.SelectedPath() == std::optional<std::wstring>(File.generic_wstring()));
	REQUIRE(::IsWindowEnabled(Owner.hwnd()));
}

TEST_CASE("IMPORT-DLG cancel close and reopen", "[import][harness][win32]")
{
	TestWindow Owner;
	S_PORT_LOG Log;
	C_IMPORT_DIALOG Dialog(Log.Ports());
	REQUIRE(Dialog.Open(module(), Owner.hwnd()));
	REQUIRE_FALSE(Dialog.Open(module(), Owner.hwnd()));
	click(Dialog.Hwnd(), IDCANCEL);
	REQUIRE_FALSE(Dialog.IsOpen());
	REQUIRE_FALSE(Dialog.Accepted());

	REQUIRE(Dialog.Open(module(), Owner.hwnd()));
	Log.Answers = { std::wstring(L"C:/chosen.txt") };
	click(Dialog.Hwnd(), ID_BROWSE);
	::SendMessageW(Dialog.Hwnd(), WM_CLOSE, 0, 0);
	REQUIRE_FALSE(Dialog.IsOpen());
	REQUIRE_FALSE(Dialog.Accepted());
	// 다시 열면 빈 칸이다(원본은 부를 때마다 새 대화 상자다).
	REQUIRE(Dialog.Open(module(), Owner.hwnd()));
	REQUIRE(window_text(Dialog.PathHwnd()).empty());
	REQUIRE_FALSE(Dialog.SelectedPath().has_value());
}

TEST_CASE("IMPORT-DLG keyboard follows the original tab order and default buttons", "[import][harness][win32]")
{
	TestWindow Owner(TestWindowOptions{ L"import owner", 600, 400, true });
	S_PORT_LOG Log;
	C_IMPORT_DIALOG Dialog(Log.Ports());
	REQUIRE(Dialog.Open(module(), Owner.hwnd()));
	const HWND hDialog = Dialog.Hwnd();
	const HWND hOk = ::GetDlgItem(hDialog, IDOK);
	const HWND hCancel = ::GetDlgItem(hDialog, IDCANCEL);

	// 경로 칸에서 Enter = 기본 단추(OK).
	REQUIRE(press(hDialog, VK_RETURN));
	REQUIRE(Log.Warnings == std::vector{ CHOOSE_WARNING });
	REQUIRE(Log.Picks.empty());

	REQUIRE(press(hDialog, VK_TAB));
	REQUIRE(::GetFocus() == Dialog.BrowseHwnd());
	// 포커스를 받은 단추가 기본 단추가 된다(원본 autoDefault).
	REQUIRE(press(hDialog, VK_RETURN));
	REQUIRE(Log.Picks.size() == 1);
	REQUIRE(Log.Warnings.size() == 1);
	REQUIRE(press(hDialog, VK_TAB));
	REQUIRE(::GetFocus() == hOk);
	REQUIRE(press(hDialog, VK_TAB));
	REQUIRE(::GetFocus() == hCancel);
	REQUIRE(press(hDialog, VK_TAB));
	REQUIRE(::GetFocus() == Dialog.PathHwnd());
	REQUIRE(LOWORD(::SendMessageW(hDialog, DM_GETDEFID, 0, 0)) == IDOK);

	REQUIRE(press(hDialog, VK_ESCAPE));
	REQUIRE_FALSE(Dialog.IsOpen());
	REQUIRE_FALSE(Dialog.Accepted());

	REQUIRE(Dialog.Open(module(), Owner.hwnd()));
	REQUIRE(press(Dialog.Hwnd(), VK_TAB));
	REQUIRE(press(Dialog.Hwnd(), VK_TAB));
	REQUIRE(press(Dialog.Hwnd(), VK_TAB));
	REQUIRE(press(Dialog.Hwnd(), VK_RETURN));
	REQUIRE_FALSE(Dialog.IsOpen());
	REQUIRE(Log.Warnings.size() == 1);
}

TEST_CASE("IMPORT-DLG is modal over the thread windows and restores them", "[import][harness][win32]")
{
	TestWindow Owner;
	TestWindow Second(TestWindowOptions{ L"second window", 300, 200, true });
	TestWindow Disabled(TestWindowOptions{ L"disabled window", 300, 200, true });
	::EnableWindow(Disabled.hwnd(), FALSE);
	S_PORT_LOG Log;
	C_IMPORT_DIALOG Dialog(Log.Ports());
	REQUIRE(Dialog.Open(module(), Owner.hwnd()));
	REQUIRE_FALSE(::IsWindowEnabled(Owner.hwnd()));
	REQUIRE_FALSE(::IsWindowEnabled(Second.hwnd()));
	REQUIRE(::IsWindowEnabled(Dialog.Hwnd()));
	Dialog.Cancel();
	REQUIRE(::IsWindowEnabled(Owner.hwnd()));
	REQUIRE(::IsWindowEnabled(Second.hwnd()));
	REQUIRE_FALSE(::IsWindowEnabled(Disabled.hwnd()));

	// 소유자가 파괴되면 대화 상자도 닫히고 막은 창이 되살아난다.
	auto pOwner = std::make_unique<TestWindow>();
	REQUIRE(Dialog.Open(module(), pOwner->hwnd()));
	REQUIRE_FALSE(::IsWindowEnabled(Second.hwnd()));
	pOwner.reset();
	REQUIRE_FALSE(Dialog.IsOpen());
	REQUIRE_FALSE(Dialog.Accepted());
	REQUIRE(::IsWindowEnabled(Second.hwnd()));
}

TEST_CASE("IMPORT-DLG refuses to open without injected ports", "[import][harness][win32]")
{
	TestWindow Owner;
	S_PORT_LOG Log;
	S_IMPORT_DIALOG_PORTS NoPicker = Log.Ports();
	NoPicker.PickFile = nullptr;
	S_IMPORT_DIALOG_PORTS NoReporter = Log.Ports();
	NoReporter.ReportWarning = nullptr;
	C_IMPORT_DIALOG First(std::move(NoPicker));
	C_IMPORT_DIALOG Second(std::move(NoReporter));
	REQUIRE_FALSE(First.Open(module(), Owner.hwnd()));
	REQUIRE_FALSE(Second.RunModal(module(), Owner.hwnd()));
	REQUIRE(::IsWindowEnabled(Owner.hwnd()));
}

TEST_CASE("IMPORT-DLG modal run starts the import with the document read after accept", "[import][harness][win32]")
{
	C_IMPORT_FIXTURE Fixture("modal");
	const std::filesystem::path File = Fixture.Temp.File(L"가져올.txt", "modal body");
	C_IMPORT_WORKER_HOST Host;
	REQUIRE(Host.Initialize(module()));
	const auto pController = Fixture.Controller(Host);
	TestWindow Owner;
	S_PORT_LOG Log;
	std::string sActive = "not-yet";
	int nDocumentReads = 0;
	bool bAccept = true;
	Owner.set_handler([&](UINT _uMessage, WPARAM, LPARAM, LRESULT& _Result)
	{
		if (_uMessage != WM_APP + 30) { return false; }
		const HWND hDialog = find_import_dialog();
		if (hDialog)
		{
			if (bAccept)
			{
				click(hDialog, ID_BROWSE);
				sActive = "document-1";
				click(hDialog, IDOK);
			}
			if (::IsWindow(hDialog)) { click(hDialog, IDCANCEL); }
		}
		_Result = 0;
		return true;
	});
	const auto active = [&]() -> std::optional<std::string> { ++nDocumentReads; return(sActive); };

	bAccept = false;
	::PostMessageW(Owner.hwnd(), WM_APP + 30, 0, 0);
	REQUIRE_FALSE(pynote::shell::RunImportDialog(module(), Owner.hwnd(), pController.get(), "window-1",
		active, Log.Ports()));
	REQUIRE(nDocumentReads == 0);
	REQUIRE(pController->PendingCount() == 0);

	bAccept = true;
	Log.Answers = { File.generic_wstring() };
	::PostMessageW(Owner.hwnd(), WM_APP + 30, 0, 0);
	REQUIRE(pynote::shell::RunImportDialog(module(), Owner.hwnd(), pController.get(), "window-1",
		active, Log.Ports()));
	REQUIRE(nDocumentReads == 1);
	REQUIRE(::IsWindowEnabled(Owner.hwnd()));
	REQUIRE(wait_until([&]() { return(pController->PendingCount() == 0); }, std::chrono::milliseconds(5000)));
	REQUIRE(Fixture.Completed == std::vector<std::string>{ "modal body" });
	REQUIRE(Fixture.Failures.empty());

	REQUIRE_FALSE(pynote::shell::RunImportDialog(module(), Owner.hwnd(), nullptr, "window-1",
		active, Log.Ports()));
}

TEST_CASE("IMPORT-HOST reads on a worker thread and commits and reports on the owner thread", "[import][harness][win32][WTL-CAP-FI-020]")
{
	C_IMPORT_FIXTURE Fixture("threads");
	C_IMPORT_WORKER_HOST Host;
	REQUIRE(Host.Initialize(module()));
	const auto pController = Fixture.Controller(Host);

	pController->StartImport("window-1", std::string("document-1"), Fixture.Utf8File(L"a.txt", "thread body"));
	REQUIRE(wait_until([&]() { return(Fixture.Imported == 1); }, std::chrono::milliseconds(5000)));
	REQUIRE(Fixture.ReaderThread != ::GetCurrentThreadId());
	REQUIRE(Fixture.CompletionThread == ::GetCurrentThreadId());
	REQUIRE(Fixture.CardCount() == 1);

	pController->StartImport("window-1", std::string("document-1"), Fixture.Utf8File(L"blank.txt", " \r\n"));
	REQUIRE(wait_until([&]() { return(!Fixture.Failures.empty()); }, std::chrono::milliseconds(5000)));
	REQUIRE(Fixture.FailureThread == ::GetCurrentThreadId());
	REQUIRE(Fixture.Failures == std::vector<std::string>{ u8s(u8"가져올 비어 있지 않은 문단이 없습니다.") });
	REQUIRE(pController->PendingCount() == 0);
}

TEST_CASE("IMPORT-HOST keeps delivering after a router throws", "[import][harness][win32]")
{
	C_IMPORT_FIXTURE Fixture("throw");
	C_IMPORT_WORKER_HOST Host;
	REQUIRE(Host.Initialize(module()));
	const auto pController = Fixture.Controller(Host);
	Fixture.ThrowOnCompletion = true;

	pController->StartImport("window-1", std::string("document-1"), Fixture.Utf8File(L"a.txt", "first"));
	REQUIRE(wait_until([&]() { return(Fixture.Completed.size() == 1); }, std::chrono::milliseconds(5000)));
	// 원본 슬롯에서 router 가 던지면 imported 는 방출되지 않는다.
	REQUIRE(Fixture.Imported == 0);
	pController->StartImport("window-1", std::string("document-1"), Fixture.Utf8File(L"b.txt", "second"));
	REQUIRE(wait_until([&]() { return(Fixture.Imported == 1); }, std::chrono::milliseconds(5000)));
}

TEST_CASE("IMPORT-HOST shutdown discards a running import", "[import][harness][win32]")
{
	C_IMPORT_FIXTURE Fixture("shutdown");
	Fixture.Gate();
	C_IMPORT_WORKER_HOST Host;
	REQUIRE(Host.Initialize(module()));
	const auto pController = Fixture.Controller(Host);

	pController->StartImport("window-1", std::string("document-1"), Fixture.Utf8File(L"a.txt", "body"));
	REQUIRE(::WaitForSingleObject(Fixture.Entered, 5000) == WAIT_OBJECT_0);
	pController->BeginShutdown();
	::SetEvent(Fixture.Release);
	REQUIRE(wait_until([&]() { return(pController->PendingCount() == 0); }, std::chrono::milliseconds(5000)));
	REQUIRE(Fixture.CardCount() == 0);
	REQUIRE(Fixture.Completed.empty());
	REQUIRE(Fixture.Failures.empty());
	REQUIRE(Fixture.Warnings == std::vector<std::string>{
		u8s(u8"종료 중인 가져오기 준비 결과를 폐기합니다: window=window-1") });
}

TEST_CASE("IMPORT-HOST destroyed mid import joins the worker and delivers nothing", "[import][harness][win32]")
{
	const bool bExternal = GENERATE(false, true);
	C_IMPORT_FIXTURE Fixture(bExternal ? "external" : "destroy");
	Fixture.Gate();
	C_IMPORT_WORKER_HOST Host;
	REQUIRE(Host.Initialize(module()));
	auto pController = Fixture.Controller(Host);
	const app::ImportTaskRunner LateRunner = Host.TaskRunner();
	const app::ImportOwnerPoster LatePoster = Host.OwnerPoster();

	pController->StartImport("window-1", std::string("document-1"), Fixture.Utf8File(L"a.txt", "body"));
	REQUIRE(::WaitForSingleObject(Fixture.Entered, 5000) == WAIT_OBJECT_0);
	const HWND hHost = Host.Hwnd();
	// 창이 밖에서 먼저 사라지는 경우도 같은 결과여야 한다.
	if (bExternal) { REQUIRE(::DestroyWindow(hHost)); }
	std::thread Releaser([&]() { std::this_thread::sleep_for(std::chrono::milliseconds(100)); ::SetEvent(Fixture.Release); });
	Host.Destroy();
	const bool bJoined = Fixture.ReaderDone;
	Releaser.join();

	REQUIRE(bJoined);
	REQUIRE_FALSE(::IsWindow(hHost));
	REQUIRE(Host.Hwnd() == nullptr);
	pynote::harness::drain_messages();
	REQUIRE(Fixture.Completed.empty());
	REQUIRE(Fixture.Failures.empty());
	REQUIRE(Fixture.CardCount() == 0);
	// 호스트가 사라진 뒤의 포트 호출은 아무것도 하지 않는다.
	bool bRan = false;
	LateRunner([&]() { bRan = true; });
	LatePoster([&]() { bRan = true; });
	pynote::harness::drain_messages();
	REQUIRE_FALSE(bRan);
	pController.reset();
}
