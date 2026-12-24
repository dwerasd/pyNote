#include "framework.h"
#include "pynote/harness/app_fixture.h"

#include "CSearchDialog.h"
#include "pynote/core/application/card_service.h"
#include "pynote/core/application/purge_service.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/migration_runner.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/win32_harness.h"
#include "pynote/platform/win32_device_settings.h"

#include <catch_amalgamated.hpp>

#include <CommCtrl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <utility>

#pragma comment(lib, "Comctl32")

// 제품에서는 WinMain.cpp 가 갖는 정의다. 시험 실행 파일은 wWinMain 을 링크하지 않는다.
dk::C_CONFIG* g_pConfig = nullptr;
dk::C_LOG* g_pLog = nullptr;

namespace
{
	constexpr wchar_t REGISTRY_PREFIX[] = L"Software\\NoteExTests\\";

	SRWLOCK g_CaptureLock = SRWLOCK_INIT;
	std::vector<std::wstring> g_CapturedLines;

	std::string utf8(const std::wstring& _sValue)
	{
		if (_sValue.empty()) { return(std::string{}); }
		const int nSize = ::WideCharToMultiByte(CP_UTF8, 0, _sValue.data(),
			static_cast<int>(_sValue.size()), nullptr, 0, nullptr, nullptr);
		std::string Result(static_cast<std::size_t>(nSize), '\0');
		::WideCharToMultiByte(CP_UTF8, 0, _sValue.data(), static_cast<int>(_sValue.size()),
			Result.data(), nSize, nullptr, nullptr);
		return(Result);
	}

	std::filesystem::path wide_path(const std::string& _sUtf8)
	{
		return(std::filesystem::path(std::u8string(_sUtf8.begin(), _sUtf8.end())));
	}

	std::wstring lower(std::wstring _sValue)
	{
		std::transform(_sValue.begin(), _sValue.end(), _sValue.begin(),
			[](wchar_t _c) { return(static_cast<wchar_t>(std::towlower(_c))); });
		return(_sValue);
	}

	// 디스크를 보지 않는 사전식 포함 판정이다. 상대 경로와 .. 로 빠져나가는 경로는 거짓이다.
	bool is_inside(const std::filesystem::path& _Candidate, const std::filesystem::path& _Root)
	{
		if (!_Candidate.is_absolute() || !_Root.is_absolute()) { return(false); }
		const std::wstring sRoot = lower(_Root.lexically_normal().native());
		const std::wstring sCandidate = lower(_Candidate.lexically_normal().native());
		return(!sRoot.empty() && sCandidate.size() > sRoot.size() &&
			sCandidate.compare(0, sRoot.size(), sRoot) == 0 &&
			(sRoot.back() == L'\\' || sCandidate[sRoot.size()] == L'\\'));
	}

	std::filesystem::path temp_directory()
	{
		wchar_t Buffer[32768] = {};
		const DWORD nLength = ::GetTempPathW(static_cast<DWORD>(std::size(Buffer)), Buffer);
		return(std::filesystem::path(std::wstring(Buffer, nLength)));
	}

	std::wstring unique_suffix()
	{
		static std::atomic<unsigned> nSequence{ 0 };
		return(std::to_wstring(::GetCurrentProcessId()) + L"-" +
			std::to_wstring(::GetTickCount64()) + L"-" + std::to_wstring(++nSequence));
	}

	std::string next_id(const char* _pszPrefix)
	{
		static std::atomic<unsigned> nSequence{ 0 };
		return(std::string(_pszPrefix) + "-" + std::to_string(++nSequence));
	}

	std::int64_t now_us()
	{
		return(std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::system_clock::now().time_since_epoch()).count());
	}

	LONG CALLBACK capture_debug_output(EXCEPTION_POINTERS* _pException)
	{
		const EXCEPTION_RECORD* pRecord = _pException->ExceptionRecord;
		// DBG_PRINTEXCEPTION_WIDE_C - OutputDebugStringW 가 던지는 예외다.
		if (pRecord->ExceptionCode == 0x4001000A && pRecord->NumberParameters >= 2)
		{
			const auto* pText = reinterpret_cast<const wchar_t*>(pRecord->ExceptionInformation[1]);
			::AcquireSRWLockExclusive(&g_CaptureLock);
			g_CapturedLines.emplace_back(pText ? pText : L"");
			::ReleaseSRWLockExclusive(&g_CaptureLock);
		}
		return(EXCEPTION_CONTINUE_SEARCH);
	}

	bool g_bRunTimedOut = false;

	void CALLBACK run_timeout(HWND, UINT, UINT_PTR, DWORD)
	{
		g_bRunTimedOut = true;
		::PostQuitMessage(-1);
	}

	void require_isolated(
		const pynote::harness::S_APP_LOCATIONS& _Locations, const std::filesystem::path& _Root)
	{
		const std::string sReason = pynote::harness::CheckAppIsolation(_Locations, _Root);
		if (!sReason.empty()) { throw std::runtime_error("app fixture isolation: " + sReason); }
	}
}

namespace pynote::harness
{
	namespace storage = pynote::core::storage;
	namespace domain = pynote::core::domain;
	namespace app = pynote::core::application;

	std::string CheckAppIsolation(
		const S_APP_LOCATIONS& _Locations, const std::filesystem::path& _FixtureRoot)
	{
		if (!is_inside(_FixtureRoot, temp_directory())) { return("fixture root is not under TEMP"); }
		if (!is_inside(_Locations.Database, _FixtureRoot))
		{
			return("database path is outside the fixture folder");
		}
		if (!is_inside(_Locations.LocalAppData, _FixtureRoot))
		{
			return("LOCALAPPDATA is outside the fixture folder");
		}
		const std::wstring sPrefix = lower(REGISTRY_PREFIX);
		const std::wstring sRegistry = lower(_Locations.sRegistryRoot);
		if (sRegistry.size() <= sPrefix.size() || sRegistry.compare(0, sPrefix.size(), sPrefix) != 0)
		{
			return("registry root is outside Software\\NoteExTests");
		}
		return(std::string{});
	}

	C_DEBUG_OUTPUT_CAPTURE::C_DEBUG_OUTPUT_CAPTURE()
	{
		::AcquireSRWLockExclusive(&g_CaptureLock);
		g_CapturedLines.clear();
		::ReleaseSRWLockExclusive(&g_CaptureLock);
		m_pHandler = ::AddVectoredExceptionHandler(1, &capture_debug_output);
	}

	C_DEBUG_OUTPUT_CAPTURE::~C_DEBUG_OUTPUT_CAPTURE()
	{
		if (m_pHandler) { ::RemoveVectoredExceptionHandler(m_pHandler); }
	}

	bool C_DEBUG_OUTPUT_CAPTURE::Contains(const std::wstring& _sText) const
	{
		::AcquireSRWLockShared(&g_CaptureLock);
		const bool bFound = std::any_of(g_CapturedLines.begin(), g_CapturedLines.end(),
			[&](const std::wstring& _sLine) { return(_sLine.find(_sText) != std::wstring::npos); });
		::ReleaseSRWLockShared(&g_CaptureLock);
		return(bFound);
	}

	C_APP_FIXTURE::C_APP_FIXTURE()
	{
		const std::wstring sSuffix = unique_suffix();
		m_Root = temp_directory() / (L"NoteEx-app-test-" + sSuffix);
		std::filesystem::create_directories(m_Root);
		m_Locations.Database = m_Root / L"data" / L"pynote.sqlite3";
		m_Locations.LocalAppData = m_Root / L"local";
		m_Locations.sRegistryRoot = REGISTRY_PREFIX + sSuffix;
		// 앱이 만들면 현재 디렉터리에 log-NoteEx 폴더가 생긴다.
		if (!g_pLog) { g_pLog = new dk::C_LOG(); }
	}

	C_APP_FIXTURE::~C_APP_FIXTURE()
	{
		// 던지지 않되, 띄운 앱을 내리다 실패했거나 창이 남았으면 그 시험의 실패로 남긴다.
		// 띄운 적 없는 픽스처는 다른 픽스처의 창을 세지 않도록 건너뛴다.
		try
		{
			if (m_App || m_bEnvironmentChanged)
			{
				try { this->Stop(); }
				catch (const std::exception& _Error) { FAIL_CHECK("app fixture cleanup: " << _Error.what()); }
				catch (...) { FAIL_CHECK("app fixture cleanup: unknown exception"); }
			}
			std::error_code Error;
			std::filesystem::remove_all(m_Root, Error);
			if (Error) { WARN("app fixture: temporary folder was not removed: " << Error.message()); }
		}
		catch (...) {}
	}

	void C_APP_FIXTURE::WithDatabase(
		const std::function<void(storage::C_DATABASE&, storage::C_REPOSITORIES&)>& _Action)
	{
		require_isolated(m_Locations, m_Root);
		if (m_App) { throw std::logic_error("app fixture: application is running"); }
		std::filesystem::create_directories(m_Locations.Database.parent_path());
		storage::C_DATABASE Database;
		if (!Database.Open(utf8(m_Locations.Database.native())))
		{
			throw std::runtime_error("app fixture: " + Database.LastError());
		}
		storage::C_MIGRATION_RUNNER Runner;
		if (Runner.Run(Database) != storage::E_MIGRATE_RESULT::Ok)
		{
			throw std::runtime_error("app fixture: " + Runner.LastError());
		}
		storage::C_REPOSITORIES Repositories(Database);
		_Action(Database, Repositories);
	}

	S_APPLICATION_SERVICES C_APP_FIXTURE::services_()
	{
		S_APPLICATION_SERVICES Services;
		Services.sSettingsRegistryRoot = m_Locations.sRegistryRoot;
		Services.nShowCommand = SW_SHOWNOACTIVATE;
		Services.ShowMessage = [this](HWND _hParent, const std::wstring& _sTitle,
			const std::wstring& _sText, UINT _nIcon)
		{
			Messages.push_back({ _hParent, _sTitle, _sText, _nIcon });
		};
		Services.BringToFront = [this](HWND _hWindow)
		{
			if (OnBringToFront) { OnBringToFront(_hWindow); }
			Fronted.push_back(_hWindow);
		};
		Services.AskLeave = [this](HWND)
		{
			++nLeaveAsks;
			if (OnAskLeave) { OnAskLeave(); }
			return(LeaveChoice);
		};
		Services.AskDragDelete = [](HWND) { return(C_DOCUMENT_PAGE::E_DRAG_DELETE_CHOICE::Cancel); };
		Services.AskHistoryRestore = [this](HWND, const std::wstring&, const std::wstring&)
		{
			++nHistoryRestoreAsks;
			return(bHistoryRestoreAnswer);
		};
		Services.ShowHistoryFailure = [this](HWND, const std::wstring&, const std::wstring& _sText)
		{
			HistoryFailures.push_back(_sText);
		};
		Services.TrackContextMenu = [](HMENU, POINT) { return(0U); };
		Services.RunDrag = [](IDataObject*, IDropSource*, DWORD, DWORD* _pEffect)
		{
			if (_pEffect) { *_pEffect = DROPEFFECT_NONE; }
			return(DRAGDROP_S_CANCEL);
		};
		Services.ShowAbout = [this](HWND) { ++nAboutShown; };
		Services.PickImportFile = [this](HWND _hOwner)
		{
			PickOwners.push_back(_hOwner);
			return(sPickedImportFile);
		};
		Services.AskRecovery = [this](HWND, const core::application::S_DRAFT_RECOVERY_CANDIDATE& _Candidate,
			C_DOCUMENT_PAGE::E_RECOVERY_CONTEXT _eContext)
		{
			return(OnAskRecovery ? OnAskRecovery(_Candidate, _eContext)
				: core::application::E_DRAFT_DISPOSITION::Later);
		};
		Services.PickFile = [this](HWND, const S_FILE_PICK& _Request)
		{
			FilePicks.push_back(_Request);
			std::optional<S_PICKED_FILE> Answer;
			if (!FileAnswers.empty())
			{
				Answer = FileAnswers.front();
				FileAnswers.erase(FileAnswers.begin());
			}
			return(Answer);
		};
		Services.PickExportNewline = [this](HWND)
		{
			++nNewlineAsks;
			return(NewlineAnswer);
		};
		Services.RunSettingsDialog = [this](C_SETTINGS_DIALOG& _Dialog, HINSTANCE _hInstance, HWND _hOwner)
		{
			if (OnRunSettings) { OnRunSettings(_Dialog, _hInstance, _hOwner); }
		};
		Services.DocumentPrompts.ConfirmDefaultNo = [this](HWND, const std::wstring& _sTitle, const std::wstring&)
		{
			DocumentAsks.push_back(_sTitle);
			if (OnDocumentAsk) { OnDocumentAsk(); }
			return(bDocumentConfirm);
		};
		Services.DocumentPrompts.InputText = [this](HWND, const std::wstring& _sTitle, const std::wstring&,
			const std::wstring&)
		{
			DocumentAsks.push_back(_sTitle);
			if (OnDocumentAsk) { OnDocumentAsk(); }
			return(DocumentInput);
		};
		Services.RunCardTrashDialog = [this](C_CARD_TRASH_DIALOG& _Dialog, HINSTANCE _hInstance, HWND _hOwner)
		{
			if (OnRunCardTrash) { OnRunCardTrash(_Dialog, _hInstance, _hOwner); }
		};
		Services.DocumentPrompts.Message = [this](HWND _hParent, shell::E_DOCUMENT_MESSAGE,
			const std::wstring& _sTitle, const std::wstring& _sText)
		{
			Messages.push_back({ _hParent, _sTitle, _sText, 0U });
		};
		Services.PickOpenPath = [this](HWND) { ++nOpenPicks; return(OpenPick); };
		Services.FilePrompts.PickSavePath = [this](HWND, const std::wstring& _sDefaultName)
		{
			++nSavePicks;
			sSaveDefaultName = _sDefaultName;
			return(SavePick);
		};
		Services.FilePrompts.AskExternalChange = [this](HWND, const std::wstring&)
		{
			++nExternalAsks;
			return(ExternalChoice);
		};
		Services.FilePrompts.AskReloadChanged = [this](HWND, const std::wstring&)
		{
			++nReloadAsks;
			return(bReloadChanged);
		};
		Services.FilePrompts.AskCopyImport = [this](HWND _hOwner, const std::wstring&)
		{
			++nCopyAsks;
			if (OnAskCopyImport) { OnAskCopyImport(_hOwner); }
			return(bCopyImport);
		};
		return(Services);
	}

	CApplication::E_INITIALIZE_RESULT C_APP_FIXTURE::TryStart(const std::vector<std::wstring>& _Paths)
	{
		require_isolated(m_Locations, m_Root);
		if (m_App) { throw std::logic_error("app fixture: application is already running"); }

		if (!m_bEnvironmentChanged)
		{
			wchar_t Buffer[32768] = {};
			const DWORD nLength = ::GetEnvironmentVariableW(
				L"LOCALAPPDATA", Buffer, static_cast<DWORD>(std::size(Buffer)));
			m_sSavedLocalAppData.reset();
			if (nLength != 0) { m_sSavedLocalAppData = std::wstring(Buffer, nLength); }
		}
		// 옮기지 못한 채 앱을 만들면 장치 설정이 사용자의 INI 를 읽는다.
		if (::SetEnvironmentVariableW(L"LOCALAPPDATA", m_Locations.LocalAppData.c_str()) == FALSE)
		{
			throw std::runtime_error("app fixture isolation: LOCALAPPDATA could not be redirected");
		}
		m_bEnvironmentChanged = true;

		m_App = std::make_unique<CApplication>(this->services_());
		platform::S_WIN32_STARTUP_OPTIONS Options;
		Options.sDatabasePath = m_Locations.Database.native();
		Options.Paths = _Paths;
		const auto eResult = m_App->Initialize(::GetModuleHandleW(nullptr), Options);
		if (eResult == CApplication::E_INITIALIZE_RESULT::Primary &&
			!is_inside(wide_path(m_App->Settings().IniPath()), m_Root))
		{
			this->Stop();
			throw std::runtime_error("app fixture isolation: settings INI is outside the fixture folder");
		}
		return(eResult);
	}

	void C_APP_FIXTURE::Start(const std::vector<std::wstring>& _Paths)
	{
		if (this->TryStart(_Paths) != CApplication::E_INITIALIZE_RESULT::Primary)
		{
			this->Stop();
			throw std::runtime_error("app fixture: application did not start");
		}
		Pump();
	}

	void C_APP_FIXTURE::Stop()
	{
		// Shutdown 이나 Pump 가 던져도 LOCALAPPDATA 는 되돌린다.
		struct S_ENVIRONMENT_RESTORE
		{
			C_APP_FIXTURE& Fixture;
			~S_ENVIRONMENT_RESTORE()
			{
				if (!Fixture.m_bEnvironmentChanged) { return; }
				::SetEnvironmentVariableW(L"LOCALAPPDATA",
					Fixture.m_sSavedLocalAppData ? Fixture.m_sSavedLocalAppData->c_str() : nullptr);
				Fixture.m_bEnvironmentChanged = false;
			}
		} Restore{ *this };

		if (m_App)
		{
			m_App->Shutdown();
			m_App.reset();
			// 마지막 창이 닫히며 남긴 WM_QUIT 이 다음 실행으로 새지 않게 비운다.
			Pump();
		}
		if (NativeMainWindowCount() != 0 || Dispatcher() != nullptr)
		{
			throw std::runtime_error("app fixture: windows survived the shutdown");
		}
	}

	int C_APP_FIXTURE::Run()
	{
		g_bRunTimedOut = false;
		const UINT_PTR nTimer = ::SetTimer(nullptr, 0, 10000, &run_timeout);
		const int nResult = this->App().Run();
		::KillTimer(nullptr, nTimer);
		return(g_bRunTimedOut ? -1 : nResult);
	}

	void C_APP_FIXTURE::SeedDeviceSettings(const std::string& _sLines)
	{
		require_isolated(m_Locations, m_Root);
		if (m_App) { throw std::logic_error("app fixture: application is running"); }
		const auto Directory = m_Locations.LocalAppData / L"pyNote" / L"pyNote";
		std::filesystem::create_directories(Directory);
		std::ofstream Output(Directory / L"NoteEx.ini", std::ios::binary | std::ios::trunc);
		Output << "[device]\n" << _sLines;
	}

	HWND C_APP_FIXTURE::Dispatcher()
	{
		HWND hWindow = nullptr;
		while ((hWindow = ::FindWindowExW(
			HWND_MESSAGE, hWindow, L"NoteExApplicationDispatcher", nullptr)) != nullptr)
		{
			DWORD nProcess = 0;
			::GetWindowThreadProcessId(hWindow, &nProcess);
			if (nProcess == ::GetCurrentProcessId()) { return(hWindow); }
		}
		return(nullptr);
	}

	CApplication& C_APP_FIXTURE::App()
	{
		if (!m_App) { throw std::logic_error("app fixture: application is not running"); }
		return(*m_App);
	}

	C_MAIN& C_APP_FIXTURE::Window(std::size_t _nIndex) { return(*this->App().Windows().at(_nIndex)); }
	std::size_t C_APP_FIXTURE::WindowCount() { return(this->App().Windows().size()); }

	void C_APP_FIXTURE::Pump() { drain_messages(4096); }

	std::size_t C_APP_FIXTURE::NativeMainWindowCount()
	{
		std::size_t nCount = 0;
		::EnumThreadWindows(::GetCurrentThreadId(), [](HWND _hWindow, LPARAM _lParam) -> BOOL
		{
			wchar_t ClassName[64] = {};
			::GetClassNameW(_hWindow, ClassName, static_cast<int>(std::size(ClassName)));
			if (std::wstring(ClassName) == L"NoteExMainWindow")
			{
				++*reinterpret_cast<std::size_t*>(_lParam);
			}
			return(TRUE);
		}, reinterpret_cast<LPARAM>(&nCount));
		return(nCount);
	}

	std::string C_APP_FIXTURE::CreateDocument(const std::string& _sTitle, std::int64_t _nUpdatedAtUs)
	{
		domain::S_DOCUMENT Document;
		Document.sId = next_id("document");
		Document.sTitle = _sTitle;
		Document.nCreatedAtUs = _nUpdatedAtUs;
		Document.nUpdatedAtUs = _nUpdatedAtUs;
		const auto Create = [&](storage::C_REPOSITORIES& _Repositories)
		{
			if (_Repositories.CreateDocument(Document) != storage::E_REPO_RESULT::Ok)
			{
				throw std::runtime_error("app fixture: document seed failed");
			}
		};
		if (m_App) { Create(m_App->Repositories()); }
		else { this->WithDatabase([&](auto&, auto& _Repositories) { Create(_Repositories); }); }
		return(Document.sId);
	}

	std::string C_APP_FIXTURE::CreateCard(const std::string& _sDocumentId, const std::string& _sBody)
	{
		domain::S_CARD Card;
		const auto Create = [&](app::C_CARD_SERVICE& _Service)
		{
			if (_Service.CreateCard(_sDocumentId, _sBody, domain::E_CAPTURE_OPERATION_SOURCE::Typing,
				std::nullopt, &Card) != app::E_CARD_SERVICE_RESULT::Ok)
			{
				throw std::runtime_error("app fixture: card seed failed");
			}
		};
		if (m_App) { Create(m_App->CardService()); }
		else
		{
			this->WithDatabase([&](auto& _Database, auto& _Repositories)
			{
				const domain::C_PARAGRAPH_PARSER Parser;
				app::C_CARD_SERVICE Service(_Database, _Repositories, Parser,
					[]() { return(now_us()); }, []() { return(next_id("card-seed")); });
				Create(Service);
			});
		}
		return(Card.sId);
	}

	domain::S_CARD C_APP_FIXTURE::Card(const std::string& _sCardId)
	{
		domain::S_CARD Card;
		const auto Read = [&](storage::C_REPOSITORIES& _Repositories)
		{
			if (_Repositories.GetCard(_sCardId, &Card) != storage::E_REPO_RESULT::Ok)
			{
				throw std::runtime_error("app fixture: card not found");
			}
		};
		if (m_App) { Read(m_App->Repositories()); }
		else { this->WithDatabase([&](auto&, auto& _Repositories) { Read(_Repositories); }); }
		return(Card);
	}

	domain::S_DOCUMENT C_APP_FIXTURE::Document(const std::string& _sDocumentId)
	{
		domain::S_DOCUMENT Result;
		if (this->App().Repositories().GetDocument(_sDocumentId, &Result) != storage::E_REPO_RESULT::Ok)
		{
			throw std::runtime_error("app fixture: document not found");
		}
		return(Result);
	}

	std::vector<domain::S_DRAFT> C_APP_FIXTURE::Drafts(const std::string& _sDocumentId)
	{
		std::vector<domain::S_DRAFT> Result;
		if (this->App().Repositories().ListDrafts(_sDocumentId, &Result) != storage::E_REPO_RESULT::Ok)
		{
			throw std::runtime_error("app fixture: draft list failed");
		}
		return(Result);
	}

	std::size_t C_APP_FIXTURE::RevisionCount(const std::string& _sCardId)
	{
		std::vector<domain::S_CARD_REVISION> Result;
		if (this->App().Repositories().ListRevisions(_sCardId, &Result) != storage::E_REPO_RESULT::Ok)
		{
			throw std::runtime_error("app fixture: revision list failed");
		}
		return(Result.size());
	}

	void C_APP_FIXTURE::PurgeDocument(const std::string& _sDocumentId)
	{
		app::C_PURGE_SERVICE Purge(this->App().Database(), this->App().Repositories(),
			[]() { return(now_us()); });
		app::S_PURGE_RESULT Result;
		if (Purge.PurgeDocument(_sDocumentId, 0, &Result) != app::E_PURGE_RESULT::Ok)
		{
			throw std::runtime_error("app fixture: " + this->App().Database().LastError());
		}
	}

	void C_APP_FIXTURE::Type(C_MAIN& _Window, const std::wstring& _sText)
	{
		for (const wchar_t cUnit : _sText)
		{
			send_message(_Window.DocumentPage().EditorHwnd(), WM_CHAR, cUnit, 1);
		}
	}

	std::wstring C_APP_FIXTURE::StatusText(const C_MAIN& _Window)
	{
		const HWND hStatus = _Window.StatusHwnd();
		const auto nLength = LOWORD(::SendMessageW(hStatus, SB_GETTEXTLENGTHW, 0, 0));
		std::wstring sText(static_cast<std::size_t>(nLength) + 1, L'\0');
		::SendMessageW(hStatus, SB_GETTEXTW, 0, reinterpret_cast<LPARAM>(sText.data()));
		sText.resize(nLength);
		return(sText);
	}

	void C_APP_FIXTURE::Execute(const std::string& _sSql)
	{
		const auto Run = [&](storage::C_DATABASE& _Database)
		{
			if (!_Database.Execute(_sSql)) { throw std::runtime_error("app fixture: " + _Database.LastError()); }
		};
		if (m_App) { Run(m_App->Database()); }
		else { this->WithDatabase([&](auto& _Database, auto&) { Run(_Database); }); }
	}
}
