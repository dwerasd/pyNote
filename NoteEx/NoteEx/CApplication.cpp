#include "framework.h"
#include "CApplication.h"

#include "CChangeBus.h"
#include "CDocumentListDialog.h"
#include "CDocumentListShell.h"
#include "CHistoryView.h"
#include "CMain.h"
#include "CMessageBoxLabels.h"
#include "CSearchDialog.h"
#include "CSettingsDialog.h"
#include "CThreadModalGuard.h"
#include "CWindowLayout.h"
#include "pynote/core/application/card_service.h"
#include "pynote/core/application/document_service.h"
#include "pynote/core/application/draft_coordinator.h"
#include "pynote/core/application/purge_service.h"
#include "pynote/core/application/save_coordinator.h"
#include "pynote/core/application/search_result_plan.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/application/workspace_state.h"
#include "pynote/core/domain/models.h"
#include "pynote/core/storage/backup.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/migration_runner.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/platform/win32_device_settings.h"
#include "pynote/platform/win32_file_system.h"

#include <D2DWrapp/D2DBrushCache.h>
#include <D2DWrapp/D2DDevice.h>
#include <D2DWrapp/D2DText.h>

#include <commdlg.h>
#include <sqlite3/sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <utility>
#include <vector>

namespace
{
	constexpr wchar_t DISPATCHER_CLASS[] = L"NoteExApplicationDispatcher";
	constexpr UINT WM_NOTEEX_NEW_WINDOW = WM_APP + 20;
	constexpr UINT WM_NOTEEX_RETIRE_WINDOWS = WM_APP + 21;
	// 같은 디스패처 HWND·같은 창 프로시저를 공유하므로 위 둘을 재사용하지 않는다 - 창 은퇴
	// 포스트의 lParam 0 이 std::wstring* 로 해석되면 프로세스가 죽는다.
	constexpr UINT WM_NOTEEX_OPEN_FILE = WM_APP + 22;
	constexpr UINT_PTR MAINTENANCE_TIMER_ID = 1;
	// 초안 유휴 타이머의 첫 id 다. 유지보수 타이머와 겹치지 않고 걸 때마다 새 id 라, 이미 죽인
	// 타이머의 남은 WM_TIMER 는 어느 초안에도 닿지 않는다.
	constexpr UINT_PTR DRAFT_TIMER_FIRST_ID = 0x1000;

	std::string utf8(const std::wstring& _sValue)
	{
		if (_sValue.empty()) { return(std::string{}); }
		const int nSize = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
			_sValue.data(), static_cast<int>(_sValue.size()), nullptr, 0, nullptr, nullptr);
		if (nSize <= 0) { return(std::string{}); }
		std::string Result(static_cast<std::size_t>(nSize), '\0');
		if (::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, _sValue.data(),
			static_cast<int>(_sValue.size()), Result.data(), nSize, nullptr, nullptr) != nSize)
		{
			return(std::string{});
		}
		return(Result);
	}

	std::wstring wide(const std::string& _sValue)
	{
		if (_sValue.empty()) { return(std::wstring{}); }
		const int nSize = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
			_sValue.data(), static_cast<int>(_sValue.size()), nullptr, 0);
		if (nSize <= 0) { return(std::wstring{}); }
		std::wstring Result(static_cast<std::size_t>(nSize), L'\0');
		if (::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, _sValue.data(),
			static_cast<int>(_sValue.size()), Result.data(), nSize) != nSize)
		{
			return(std::wstring{});
		}
		return(Result);
	}

	// draft 서비스와 sqlite 의 문구는 UTF-8 이고, /utf-8 없이 빌드하는 core 의 좁은 한글 리터럴
	// (storage/backup.cpp 등)은 CP949 바이트다.
	// CEILING: 둘이 한 문자열에 섞이면(backup.cpp 는 CP949 문구 뒤에 UTF-8 경로를 붙인다) 전체를
	// CP949 로 읽어 UTF-8 쪽 한글 - sqlite 문구와 파일 경로 - 이 깨진다. core 문구를 u8 로 옮기면 해소.
	std::wstring error_text(const std::string& _sValue)
	{
		std::wstring sText = wide(_sValue);
		if (!sText.empty() || _sValue.empty()) { return(sText); }
		constexpr UINT CORE_LITERAL_CODE_PAGE = 949;
		const int nSize = ::MultiByteToWideChar(CORE_LITERAL_CODE_PAGE, 0,
			_sValue.data(), static_cast<int>(_sValue.size()), nullptr, 0);
		sText.resize(static_cast<std::size_t>(nSize));
		::MultiByteToWideChar(CORE_LITERAL_CODE_PAGE, 0,
			_sValue.data(), static_cast<int>(_sValue.size()), sText.data(), nSize);
		return(sText);
	}

	std::int64_t now_us()
	{
		return(std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::system_clock::now().time_since_epoch()).count());
	}

	// quick_check 요율 제한은 시스템 시각 변경에 흔들리면 안 되므로 단조시계다
	// (core backup.h 의 MonotonicSecFn 계약 - 벽시계와 재는 것이 다르다).
	double now_monotonic_seconds()
	{
		return(std::chrono::duration<double>(
			std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	// 초안 나이와 쓰기 지연은 단조시계다(원본 draft_coordinator.py 의 time.monotonic_ns·
	// perf_counter_ns) - 벽시계를 뒤로 돌려도 연속 입력의 보호가 밀리지 않는다.
	std::int64_t steady_now_us()
	{
		return(std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	std::int64_t steady_now_ns()
	{
		return(std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	void write_draft_log(pynote::core::application::E_DRAFT_LOG_LEVEL _eLevel, const std::string& _sMessage)
	{
		using E_LEVEL = pynote::core::application::E_DRAFT_LOG_LEVEL;
		const wchar_t* pszLevel = _eLevel == E_LEVEL::Info ? L"info" :
			_eLevel == E_LEVEL::Warning ? L"warning" : L"error";
		DBGPRINT(L"[draft/%s] %s", pszLevel, error_text(_sMessage).c_str());
	}

	// 가져오기 로그는 작업 스레드에서도 불린다(DBGPRINT 의 버퍼는 스레드별이다).
	void write_import_log(pynote::core::application::E_IMPORT_LOG_LEVEL _eLevel, const std::string& _sMessage)
	{
		DBGPRINT(L"[import/%s] %s",
			_eLevel == pynote::core::application::E_IMPORT_LOG_LEVEL::Warning ? L"warning" : L"error",
			error_text(_sMessage).c_str());
	}

	// 원본 QFileDialog 의 제목·필터·기본 이름이다. 확장자는 강제하지 않는다.
	std::optional<std::wstring> pick_file_path(HWND _hParent, bool _bSave, const std::wstring& _sDefaultName)
	{
		const C_THREAD_MODAL_GUARD Guard(_hParent);
		std::vector<wchar_t> Buffer(32768, L'\0');
		_sDefaultName.copy(Buffer.data(), Buffer.size() - 1);
		OPENFILENAMEW Dialog{};
		Dialog.lStructSize = sizeof(Dialog);
		Dialog.hwndOwner = ::GetAncestor(_hParent, GA_ROOT);
		Dialog.lpstrFile = Buffer.data();
		Dialog.nMaxFile = static_cast<DWORD>(Buffer.size());
		Dialog.lpstrTitle = _bSave ? L"다른 이름으로 저장" : L"파일 열기";
		Dialog.lpstrFilter = _bSave ?
			L"모든 파일 (*)\0*.*\0텍스트 (*.txt)\0*.txt\0Markdown (*.md)\0*.md\0JSON (*.json)\0*.json\0" :
			L"텍스트 (*.txt *.md *.json *.log *.ini *.csv)\0*.txt;*.md;*.json;*.log;*.ini;*.csv\0모든 파일 (*)\0*.*\0";
		Dialog.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_HIDEREADONLY |
			(_bSave ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST);
		if (!(_bSave ? ::GetSaveFileNameW(&Dialog) : ::GetOpenFileNameW(&Dialog))) { return(std::nullopt); }
		return(std::wstring(Buffer.data()));
	}
}

S_APPLICATION_SERVICES ProductionServices()
{
	S_APPLICATION_SERVICES Services;
	Services.sSettingsRegistryRoot = L"Software\\pyNote\\pyNote";
	Services.ShowMessage = [](HWND _hParent, const std::wstring& _sTitle,
		const std::wstring& _sText, UINT _nIcon)
	{
		// 원본 QMessageBox 는 ApplicationModal 이다 - 상자가 막는 소유 창 말고도 이 스레드의 창을 막는다.
		const C_THREAD_MODAL_GUARD Guard(_hParent);
		::MessageBoxW(_hParent, _sText.c_str(), _sTitle.c_str(), MB_OK | _nIcon | MB_APPLMODAL);
	};
	// 원본 _activate_window(app.py:1082~1089) 의 4 단이다.
	Services.BringToFront = [](HWND _hWindow)
	{
		if (::IsIconic(_hWindow)) { ::ShowWindow(_hWindow, SW_RESTORE); }
		else { ::ShowWindow(_hWindow, SW_SHOW); }
		::BringWindowToTop(_hWindow);
		// 전경 전환은 OS 규칙상 거절될 수 있다 - 시도하되 활성 토큰 등록이 관측 지점이다.
		::SetForegroundWindow(_hWindow);
	};
	// 원본 _ask_close_choice 의 세 라벨이다. 기본 단추는 원본처럼 저장이고 Esc·닫기는 계속 편집이다.
	Services.AskLeave = [](HWND _hEditor)
	{
		// 질문 중에 다른 창을 고치면 그 창은 다시 묻지 않는다 - 원본처럼 전 창을 막는다.
		const C_THREAD_MODAL_GUARD Guard(_hEditor);
		const C_MESSAGE_BOX_LABELS Labels(L"저장", L"버리기", L"계속 편집");
		const int nChoice = ::MessageBoxW(_hEditor,
			L"저장하지 않은 변경이 있습니다.",
			L"미저장 초안", MB_YESNOCANCEL | MB_ICONQUESTION);
		return(nChoice == IDYES ? C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Save :
			nChoice == IDNO ? C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Discard :
			C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Cancel);
	};
	Services.AskHistoryRestore = MakeHistoryRestoreConfirm();
	Services.ShowHistoryFailure = MakeHistoryFailureNotice();
	// TPM_RETURNCMD 는 WM_COMMAND 라우팅을 아예 건너뛰고, 목록이 좌 press 에서 잡은 캡처가
	// 살아 있으면 팝업이 즉시 닫히므로 먼저 캡처를 놓는다. 소유 창을 목록 HWND 로 줄 수 없다 -
	// 실행기 시그니처가 (HMENU, POINT) 고정이다.
	Services.TrackContextMenu = [](HMENU _hMenu, POINT _Screen) -> UINT
	{
		::ReleaseCapture();
		return(static_cast<UINT>(::TrackPopupMenu(_hMenu,
			TPM_RETURNCMD | TPM_RIGHTBUTTON, _Screen.x, _Screen.y, 0,
			::GetActiveWindow(), nullptr)));
	};
	Services.RunDrag = [](IDataObject* _pData, IDropSource* _pSource, DWORD _nOkEffects,
		DWORD* _pEffect) { return(::DoDragDrop(_pData, _pSource, _nOkEffects, _pEffect)); };
	Services.ShowAbout = [](HWND _hParent)
	{
		const C_THREAD_MODAL_GUARD Guard(_hParent);
		CSimpleDialog<IDD_ABOUTBOX> dlg;
		dlg.DoModal(_hParent);
	};
	// 문서 목록의 대화상자와 설정 창은 실행기 안에서 자기 스레드 모달 가드를 건다.
	Services.DocumentPrompts = pynote::shell::MakeWin32DocumentPrompts(::GetModuleHandleW(nullptr));
	Services.RunSettingsDialog = [](C_SETTINGS_DIALOG& _Dialog, HINSTANCE _hInstance, HWND _hOwner)
	{
		static_cast<void>(_Dialog.RunModal(_hInstance, _hOwner));
	};
	Services.PickFolder = &pynote::shell::PickBackupFolder;
	Services.DraftAgeClockUs = &steady_now_us;
	Services.DraftPerformanceClockNs = &steady_now_ns;
	// 원본 QFileDialog 는 ApplicationModal 이다.
	Services.PickImportFile = [](HWND _hOwner)
	{
		const C_THREAD_MODAL_GUARD Guard(_hOwner);
		return(pynote::shell::PickImportFileWithSystemDialog(_hOwner));
	};
	// 원본 _ask_recovery_choice 의 세 라벨이다. 기본 단추는 원본처럼 복구이고 Esc·닫기는 나중에다.
	// CEILING: 원본의 접히는 상세 칸은 comctl32 v6 TaskDialog 가 있어야 한다.
	Services.AskRecovery = [](HWND _hOwner,
		const pynote::core::application::S_DRAFT_RECOVERY_CANDIDATE& _Candidate,
		C_DOCUMENT_PAGE::E_RECOVERY_CONTEXT _eContext)
	{
		const C_THREAD_MODAL_GUARD Guard(_hOwner);
		const C_MESSAGE_BOX_LABELS Labels(L"복구", L"버리기", L"나중에");
		const int nChoice = ::MessageBoxW(_hOwner,
			ComposeRecoveryQuestion(_Candidate, _eContext).c_str(),
			L"미저장 초안 발견", MB_YESNOCANCEL | MB_ICONQUESTION | MB_APPLMODAL);
		return(nChoice == IDYES ? pynote::core::application::E_DRAFT_DISPOSITION::Recover :
			nChoice == IDNO ? pynote::core::application::E_DRAFT_DISPOSITION::Discard :
			pynote::core::application::E_DRAFT_DISPOSITION::Later);
	};
	Services.PickFile = [](HWND _hParent, const S_FILE_PICK& _Request)
	{
		const C_THREAD_MODAL_GUARD Guard(_hParent);
		return(PickFileWithSystemDialog(_hParent, _Request));
	};
	Services.PickExportNewline = [](HWND _hParent)
	{
		const C_THREAD_MODAL_GUARD Guard(_hParent);
		return(PickNewlineWithDialog(_hParent));
	};
	Services.PickOpenPath = [](HWND _hParent) { return(pick_file_path(_hParent, false, std::wstring{})); };
	Services.FilePrompts.PickSavePath = [](HWND _hParent, const std::wstring& _sDefaultName)
	{
		return(pick_file_path(_hParent, true, _sDefaultName));
	};
	// CEILING: 원본의 단추 라벨은 comctl32 v6 TaskDialog 가 있어야 한다 - 단추와 뜻의 짝을 본문에 적는다.
	// 기본 단추는 원본처럼 파일과 카드를 바꾸지 않는 쪽이다.
	Services.FilePrompts.AskExternalChange = [](HWND _hEditor, const std::wstring& _sName)
	{
		const C_THREAD_MODAL_GUARD Guard(_hEditor);
		const std::wstring sText = _sName + L" 파일이 마지막 저장 뒤에 바뀌었습니다.\n"
			L"덮어쓰면 외부에서 바뀐 내용이 사라집니다.\n\n"
			L"예: 덮어쓰기 / 아니요: 파일에서 다시 읽기 / 취소: 취소";
		const int nChoice = ::MessageBoxW(_hEditor, sText.c_str(), L"파일이 외부에서 변경됨",
			MB_YESNOCANCEL | MB_DEFBUTTON3 | MB_ICONWARNING);
		return(nChoice == IDYES ? C_DOCUMENT_PAGE::E_EXTERNAL_CHOICE::Overwrite :
			nChoice == IDNO ? C_DOCUMENT_PAGE::E_EXTERNAL_CHOICE::Reload : C_DOCUMENT_PAGE::E_EXTERNAL_CHOICE::Cancel);
	};
	Services.FilePrompts.AskReloadChanged = [](HWND _hEditor, const std::wstring& _sName)
	{
		const C_THREAD_MODAL_GUARD Guard(_hEditor);
		const std::wstring sText = _sName + L" 파일이 카드 내용과 다릅니다.\n\n"
			L"확인: 파일에서 다시 읽기 / 취소: 카드 내용 유지";
		return(::MessageBoxW(_hEditor, sText.c_str(), L"파일이 외부에서 변경됨",
			MB_OKCANCEL | MB_DEFBUTTON2 | MB_ICONWARNING) == IDOK);
	};
	Services.FilePrompts.AskCopyImport = [](HWND _hEditor, const std::wstring& _sName)
	{
		const C_THREAD_MODAL_GUARD Guard(_hEditor);
		const std::wstring sText = _sName + L" 파일은 텍스트로 해석되지 않아 편집 결과를 되쓸 수 없습니다.\n"
			L"사본으로만 가져오시겠습니까?\n\n확인: 사본 가져오기 / 취소: 취소";
		return(::MessageBoxW(_hEditor, sText.c_str(), L"결속할 수 없는 파일",
			MB_OKCANCEL | MB_DEFBUTTON2 | MB_ICONWARNING) == IDOK);
	};
	return(Services);
}

std::wstring ComposeRecoveryQuestion(
	const pynote::core::application::S_DRAFT_RECOVERY_CANDIDATE& _Candidate,
	C_DOCUMENT_PAGE::E_RECOVERY_CONTEXT _eContext)
{
	// CEILING: MessageBoxW 는 스크롤이 없다 - 비교 본문은 한쪽마다 8줄·400자까지만 보인다.
	// 전체 비교는 스크롤 있는 상자가 있어야 한다.
	const auto preview = [](const std::string& _sBody)
	{
		std::wstring sBody = error_text(_sBody);
		std::size_t nKeep = 0;
		for (int nLines = 0; nKeep < sBody.size() && nKeep < 400; ++nKeep)
		{
			if (sBody[nKeep] == L'\n' && ++nLines == 8) { break; }
		}
		if (nKeep == sBody.size()) { return(sBody); }
		if (IS_HIGH_SURROGATE(sBody[nKeep - 1])) { --nKeep; }
		return(sBody.substr(0, nKeep) + L"\n(이하 생략)");
	};
	std::wstring sText = _Candidate.bCommittedIsNewer
		? L"확정본이 recovery draft보다 새롭습니다."
		: L"확정본보다 새로운 recovery draft가 있습니다.";
	sText += _eContext == C_DOCUMENT_PAGE::E_RECOVERY_CONTEXT::Startup
		? L"\n복구하면 초안 편집을 계속하고, 나중에는 초안을 보존합니다."
		: L"\n복구하면 초안으로 편집을 계속합니다.";
	sText += L"\n\n[확정본]\n" + preview(_Candidate.sCommittedText);
	sText += L"\n\n[recovery draft]\n" + preview(_Candidate.Draft.sDraftText);
	return(sText);
}

struct CApplication::S_STATE : CMessageFilter
{
	explicit S_STATE(S_APPLICATION_SERVICES _Services) : Services(std::move(_Services)) {}

	const S_APPLICATION_SERVICES Services;
	CApplication* pOwner{ nullptr };
	HINSTANCE hInstance{ nullptr };
	CAppModule Module;
	CMessageLoop MessageLoop;
	pynote::platform::C_WIN32_FILE_SYSTEM FileSystem;
	pynote::platform::C_WIN32_DEVICE_SETTINGS Settings{ FileSystem, Services.sSettingsRegistryRoot };
	pynote::platform::C_WIN32_SINGLE_INSTANCE Instance;
	// 결속 행의 synced_mtime_ns 를 읽는 자리다. 되쓰기는 W6 이므로 여기서는 Stat 만 쓴다.
	pynote::platform::C_WIN32_BINDING_FILE_SYSTEM BindingFileSystem;
	pynote::core::storage::C_DATABASE Database;
	pynote::core::storage::C_BACKUP_SERVICE BackupService{ FileSystem };
	std::unique_ptr<pynote::core::storage::C_MIGRATION_BACKUP_HOOK> MigrationBackup;
	std::unique_ptr<pynote::core::storage::C_REPOSITORIES> Repositories;
	pynote::core::domain::C_PARAGRAPH_PARSER ParagraphParser;
	std::unique_ptr<pynote::core::application::C_CARD_SERVICE> CardService;
	// 문서 목록이 처음 열릴 때 만든다. 목록 창들(Windows)보다 오래 산다.
	std::unique_ptr<pynote::core::application::C_DOCUMENT_SERVICE> DocumentService;
	std::unique_ptr<pynote::core::application::C_REPOSITORY_DRAFT_STORE> DraftStore;
	std::unique_ptr<pynote::core::application::C_DRAFT_COORDINATOR> DraftCoordinator;
	std::unique_ptr<pynote::core::application::C_SAVE_COORDINATOR> SaveCoordinator;
	C_SEARCH_DIALOG SearchDialog;
	HACCEL hAccelerator{ nullptr };
	d2d::C_D2D_DEVICE D2DDevice;
	d2d::C_D2D_BRUSH_CACHE BrushCache;
	d2d::C_D2D_TEXT TextEngine;
	pynote::core::application::C_WINDOW_REGISTRY Registry;
	pynote::core::application::C_WINDOW_LIFECYCLE Lifecycle;
	std::map<pynote::core::application::WINDOW_TOKEN, std::shared_ptr<C_MAIN>> Windows;
	std::vector<pynote::core::application::WINDOW_TOKEN> PendingRetirements;
	std::optional<pynote::shell::S_DATA_POLICY> DataPolicy;
	// 열려 있는 DB 의 절대 경로(안내 문구·백업 기본 이름).
	std::wstring sDatabaseFile;
	std::unique_ptr<pynote::core::storage::C_AUTOMATIC_BACKUP_MANAGER> BackupManager;
	std::unique_ptr<pynote::core::storage::C_PERIODIC_QUICK_CHECK> QuickCheck;
	pynote::shell::C_DOCUMENT_CHANGE_BUS ChangeBus;
	std::map<std::string, pynote::core::application::WINDOW_TOKEN> DocumentWindows;
	std::atomic<bool> bAcceptNewWindows{ false };
	HWND hDispatcher{ nullptr };
	bool bModuleInitialized{ false };
	bool bD2DInitialized{ false };
	bool bRuntimeFinalized{ false };
	bool bMessageFilterRegistered{ false };
	bool bGeometryMigrationAttempted{ false };
	bool bMaintenanceTimerActive{ false };
	std::uint64_t nIdentitySequence{ 1 };
	struct S_DRAFT_TIMER
	{
		std::string sDraftId;
		std::uint64_t nGeneration{ 0 };
	};
	std::map<UINT_PTR, S_DRAFT_TIMER> DraftTimers;
	UINT_PTR nNextDraftTimer{ DRAFT_TIMER_FIRST_ID };
	// 마지막 창 닫기·앱 종료의 질문 동안 온 파일 경로다. 거절되면 연다.
	std::vector<std::wstring> HeldPaths;
	int nHoldDepth{ 0 };
	// open_path 가 열기 도중인 깊이다(S_RETIRE_HOLD).
	int nRetireHold{ 0 };
	bool bSessionEnding{ false };
	// 기동 복구의 처분(모든 창의 페이지가 함께 본다)과 복구를 고른 후보다.
	C_DOCUMENT_PAGE::S_RECOVERY_STATE Recovery;
	std::vector<pynote::core::application::S_DRAFT_RECOVERY_CANDIDATE> Recovered;

	// ---- 파일 가져오기 ----
	// 선언 역순으로 파괴된다: 컨트롤러 -> 작업 스레드 호스트(join) -> 작업 스레드가 읽는 파이프라인.
	pynote::core::application::C_IMPORT_PIPELINE ImportPipeline{
		ParagraphParser, &pynote::platform::DecodeSystemAnsi };
	C_IMPORT_WORKER_HOST ImportHost;
	std::unique_ptr<pynote::core::application::C_IMPORT_CONTROLLER> ImportController;
	// 지금 도는 가져오기 대화 상자다. 그 사이 생긴 창을 막는다.
	C_IMPORT_DIALOG* pImportDialog{ nullptr };

	// 원본 DraftCoordinator 의 단발 QTimer 를 디스패처의 WM_TIMER 로 옮긴 자리다. 메시지 전용 창의
	// 타이머는 모달 상자의 메시지 루프에서도 돌고 창이 사라지면 함께 사라진다.
	void schedule_draft_timer(const pynote::core::application::S_DRAFT_SCHEDULER_COMMAND& _Command)
	{
		this->stop_draft_timer(_Command.sDraftId);
		if (_Command.eAction == pynote::core::application::E_DRAFT_SCHEDULER_ACTION::Cancel ||
			!::IsWindow(hDispatcher)) { return; }
		const UINT nDelay = static_cast<UINT>(std::clamp<std::int64_t>(
			_Command.nDelayMs, USER_TIMER_MINIMUM, USER_TIMER_MAXIMUM));
		const UINT_PTR nTimer = nNextDraftTimer++;
		if (::SetTimer(hDispatcher, nTimer, nDelay, nullptr) == 0)
		{
			DBGPRINT(L"초안 유휴 타이머 등록에 실패했습니다");
			return;
		}
		DraftTimers.emplace(nTimer, S_DRAFT_TIMER{ _Command.sDraftId, _Command.nGeneration });
	}

	void stop_draft_timer(const std::string& _sDraftId)
	{
		std::erase_if(DraftTimers, [&](const auto& _Entry)
		{
			if (_Entry.second.sDraftId != _sDraftId) { return(false); }
			::KillTimer(hDispatcher, _Entry.first);
			return(true);
		});
	}

	void stop_draft_timers()
	{
		for (const auto& Entry : DraftTimers) { ::KillTimer(hDispatcher, Entry.first); }
		DraftTimers.clear();
	}

	bool fire_draft_timer(UINT_PTR _nTimer)
	{
		const auto it = DraftTimers.find(_nTimer);
		if (it == DraftTimers.end()) { return(false); }
		const S_DRAFT_TIMER Timer = it->second;
		::KillTimer(hDispatcher, _nTimer);
		DraftTimers.erase(it);
		if (DraftCoordinator) { static_cast<void>(DraftCoordinator->OnTimer(Timer.sDraftId, Timer.nGeneration)); }
		return(true);
	}

	// 초안을 쥔 창이다 - 한 문서는 한 창에만 열린다.
	C_MAIN* window_for_draft(const std::string& _sDraftId)
	{
		const auto Session = DraftCoordinator->Session(_sDraftId);
		if (!Session) { return(nullptr); }
		for (const auto& Entry : Windows)
		{
			if (Entry.second && Entry.second->DocumentId() == Session->sDocumentId) { return(Entry.second.get()); }
		}
		return(nullptr);
	}

	void on_draft_scheduled(const pynote::core::application::S_DRAFT_SCHEDULER_COMMAND& _Command)
	{
		this->schedule_draft_timer(_Command);
		// core 는 dirty 편집마다 다시 건다 - 방금 고쳤다는 통지이기도 하다.
		if (_Command.eAction != pynote::core::application::E_DRAFT_SCHEDULER_ACTION::Arm) { return; }
		if (C_MAIN* pWindow = this->window_for_draft(_Command.sDraftId)) { pWindow->OnDraftEdited(); }
	}

	void on_draft_protected(const pynote::core::application::S_DRAFT_PROTECTED_EVENT& _Event)
	{
		if (C_MAIN* pWindow = this->window_for_draft(_Event.sDraftId))
		{
			pWindow->ShowDraftProtected(_Event.sDraftId, _Event.nUpdatedAtUs);
		}
	}

	void on_draft_failed(const pynote::core::application::S_DRAFT_FAILED_EVENT& _Event)
	{
		if (C_MAIN* pWindow = this->window_for_draft(_Event.sDraftId))
		{
			pWindow->ShowDraftWriteFailed(_Event.sDraftId, error_text(_Event.sMessage));
		}
	}

	// 아직 파괴되지 않은 창 수다. 닫힌 창은 은퇴 포스트가 돌 때까지 레지스트리에 남는다.
	std::size_t live_window_count() const
	{
		std::size_t nCount = 0;
		for (const auto& Window : Registry.Snapshot())
		{
			const auto it = Windows.find(Window.Token);
			if (it != Windows.end() && it->second && ::IsWindow(it->second->m_hWnd)) { ++nCount; }
		}
		return(nCount);
	}

	// 어느 스레드에서 불러도 된다. 받을지는 UI 스레드의 receive_path 가 정한다.
	void post_path(std::wstring _sPath)
	{
		if (!::IsWindow(hDispatcher)) { return; }
		auto pPath = std::make_unique<std::wstring>(std::move(_sPath));
		if (::PostMessageW(hDispatcher, WM_NOTEEX_OPEN_FILE, 0,
			reinterpret_cast<LPARAM>(pPath.get())) != FALSE)
		{
			// 디스패처가 소유권을 회수한다.
			static_cast<void>(pPath.release());
		}
	}

	void receive_path(std::wstring _sPath)
	{
		if (bAcceptNewWindows.load()) { this->open_path(_sPath); }
		else if (nHoldDepth > 0) { HeldPaths.push_back(std::move(_sPath)); }
	}

	// 닫기·종료가 거절된 뒤다. 질문을 띄운 처리기를 빠져나간 다음에 열리도록 큐에 다시 싣는다.
	void release_held_paths()
	{
		if (nHoldDepth != 0 || !bAcceptNewWindows.load()) { return; }
		for (auto& sPath : std::exchange(HeldPaths, {})) { this->post_path(std::move(sPath)); }
	}

	BOOL PreTranslateMessage(MSG* _pMessage) override
	{
		const auto Active = Registry.ActiveWindow();
		if (!Active) { return(FALSE); }
		const auto it = Windows.find(*Active);
		if (it == Windows.end() || !it->second) { return(FALSE); }
		return(pynote::shell::RouteFrameMessage(_pMessage, it->second->m_hWnd,
			[&](MSG* _pRouted) { return(it->second->PreTranslateMessage(_pRouted)); },
			hAccelerator) ? TRUE : FALSE);
	}

	std::string make_identity(const char* _pszPrefix)
	{
		return(std::string(_pszPrefix) + "-" + std::to_string(::GetCurrentProcessId()) + "-" +
			std::to_string(::GetTickCount64()) + "-" + std::to_string(nIdentitySequence++));
	}

	bool validate_policy()
	{
		constexpr char SQL[] = R"SQL(
			SELECT draft_idle_ms, split_policy, preview_lines,
			       backup_interval_hours, trash_retention_days
			FROM data_policy_settings WHERE id = 1
			)SQL";
		sqlite3_stmt* pStatement = nullptr;
		if (::sqlite3_prepare_v2(Database.Handle(), SQL, -1, &pStatement, nullptr) != SQLITE_OK) { return(false); }
		const int nStep = ::sqlite3_step(pStatement);
		const bool bValid = nStep == SQLITE_ROW && ::sqlite3_column_int64(pStatement, 0) >= 0 &&
			::sqlite3_column_text(pStatement, 1) != nullptr && ::sqlite3_column_int64(pStatement, 2) >= 0 &&
			::sqlite3_column_int64(pStatement, 3) >= 0 && ::sqlite3_column_int64(pStatement, 4) >= 0;
		::sqlite3_finalize(pStatement);
		return(bValid);
	}

	bool initialize_storage(const std::wstring& _sDatabasePath)
	{
		std::error_code Error;
		const std::filesystem::path Absolute = std::filesystem::absolute(_sDatabasePath, Error).lexically_normal();
		if (Error || Absolute.empty() || Absolute.parent_path().empty()) { return(false); }
		const std::string sDatabasePath = utf8(Absolute.native());
		const std::string sParentPath = utf8(Absolute.parent_path().native());
		if (sDatabasePath.empty() || sParentPath.empty() || !FileSystem.CreateDirectories(sParentPath)) { return(false); }
		sDatabaseFile = Absolute.native();

		const bool bHadDatabase = FileSystem.IsRegularFile(sDatabasePath) &&
			std::filesystem::file_size(Absolute, Error) > 0 && !Error;
		if (!Database.Open(sDatabasePath)) { return(false); }
		pynote::core::storage::C_MIGRATION_RUNNER Runner;
		Runner.SetExistingDatabase(bHadDatabase, sDatabasePath);
		std::wstring sBackupLocation;
		if (!Settings.GetString("backup/location", &sBackupLocation)) { return(false); }
		const auto nFirst = sBackupLocation.find_first_not_of(L" \t\r\n");
		const auto nLast = sBackupLocation.find_last_not_of(L" \t\r\n");
		std::optional<std::string> sBackupDirectory;
		if (nFirst != std::wstring::npos)
		{
			sBackupDirectory = utf8(sBackupLocation.substr(nFirst, nLast - nFirst + 1));
			if (sBackupDirectory->empty()) { return(false); }
		}
		MigrationBackup = std::make_unique<pynote::core::storage::C_MIGRATION_BACKUP_HOOK>(
			BackupService, sBackupDirectory, []() { return(now_us()); });
		Runner.SetBackupHook(std::ref(*MigrationBackup));
		if (Runner.Run(Database) != pynote::core::storage::E_MIGRATE_RESULT::Ok) { return(false); }
		if (!this->validate_policy()) { return(false); }
		// 정책 적재는 open/migration 과 validate_policy 성공 뒤다(원본 AppContext.open).
		// nullopt 는 원본이 기동을 닫는 자리이므로 여기서도 기동 실패다.
		DataPolicy = pynote::shell::LoadDataPolicy(Database);
		if (!DataPolicy) { return(false); }
		// 자동 유지보수의 백업 디렉터리 규칙은 마이그레이션 훅의 optional 규칙과 다르다
		// (원본 app.py:446~449 는 빈 설정을 DB 부모/backups 로 접는다). 위 optional 을
		// 재사용하면 "현재 디렉터리"를 뜻하는 인자와 구별이 사라진다.
		const std::string sMaintenanceBackupDirectory = sBackupDirectory
			? *sBackupDirectory
			: utf8((Absolute.parent_path() / L"backups").native());
		if (sMaintenanceBackupDirectory.empty()) { return(false); }
		BackupManager = std::make_unique<pynote::core::storage::C_AUTOMATIC_BACKUP_MANAGER>(
			BackupService, FileSystem, sDatabasePath, sMaintenanceBackupDirectory,
			DataPolicy->dBackupIntervalHours, []() { return(now_us()); });
		QuickCheck = std::make_unique<pynote::core::storage::C_PERIODIC_QUICK_CHECK>(
			Database.Handle(), DataPolicy->dBackupIntervalHours,
			[]() { return(now_monotonic_seconds()); });
		if (!BackupManager->IsValid() || !QuickCheck->IsValid()) { return(false); }
		Repositories = std::make_unique<pynote::core::storage::C_REPOSITORIES>(Database);
		CardService = std::make_unique<pynote::core::application::C_CARD_SERVICE>(
			Database, *Repositories, ParagraphParser, []() { return(now_us()); },
			[this]() { return(this->make_identity("card-data")); });
		DraftStore = std::make_unique<pynote::core::application::C_REPOSITORY_DRAFT_STORE>(
			Database, *Repositories);
		DraftCoordinator = std::make_unique<pynote::core::application::C_DRAFT_COORDINATOR>(
			*DraftStore, DataPolicy->nDraftIdleMs,
			[]() { return(now_us()); },
			Services.DraftAgeClockUs ? Services.DraftAgeClockUs
				: pynote::core::application::DraftClock(&steady_now_us),
			Services.DraftPerformanceClockNs ? Services.DraftPerformanceClockNs
				: pynote::core::application::DraftClock(&steady_now_ns),
			[this]() { return(this->make_identity("draft")); }, pynote::core::storage::TextHash,
			[this](const auto& _Command) { this->on_draft_scheduled(_Command); },
			[this](const auto& _Event) { this->on_draft_protected(_Event); },
			[this](const auto& _Event) { this->on_draft_failed(_Event); },
			pynote::core::application::MakeFileDraftEmergencyWriter(
				Absolute.parent_path() / L"recovery", BindingFileSystem));
		DraftCoordinator->SetLogSink(&write_draft_log);
		SaveCoordinator = std::make_unique<pynote::core::application::C_SAVE_COORDINATOR>(
			Database, *Repositories, *DraftCoordinator, []() { return(now_us()); },
			[this]() { return(this->make_identity("revision-event")); });
		return(true);
	}

	bool create_dispatcher()
	{
		WNDCLASSEXW Class{};
		Class.cbSize = sizeof(Class);
		Class.hInstance = hInstance;
		Class.lpfnWndProc = &S_STATE::DispatcherProcedure;
		Class.lpszClassName = DISPATCHER_CLASS;
		if (!::RegisterClassExW(&Class) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) { return(false); }
		hDispatcher = ::CreateWindowExW(0, DISPATCHER_CLASS, L"", 0, 0, 0, 0, 0,
			HWND_MESSAGE, nullptr, hInstance, this);
		return(hDispatcher != nullptr);
	}

	static LRESULT CALLBACK DispatcherProcedure(HWND _hWnd, UINT _uMessage, WPARAM _wParam, LPARAM _lParam)
	{
		auto* pState = reinterpret_cast<S_STATE*>(::GetWindowLongPtrW(_hWnd, GWLP_USERDATA));
		if (_uMessage == WM_NCCREATE)
		{
			const auto* pCreate = reinterpret_cast<const CREATESTRUCTW*>(_lParam);
			pState = static_cast<S_STATE*>(pCreate->lpCreateParams);
			::SetWindowLongPtrW(_hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pState));
		}
		if (!pState) { return(::DefWindowProcW(_hWnd, _uMessage, _wParam, _lParam)); }
		if (_uMessage == WM_NOTEEX_NEW_WINDOW)
		{
			if (pState->bAcceptNewWindows.load()) { pState->pOwner->CreateMainWindow(); }
			return(0);
		}
		if (_uMessage == WM_NOTEEX_RETIRE_WINDOWS)
		{
			pState->retire_pending();
			return(0);
		}
		if (_uMessage == WM_NOTEEX_OPEN_FILE)
		{
			// 파이프 스레드가 heap 으로 넘긴 경로다 - 소유권을 여기서 회수한다.
			const std::unique_ptr<std::wstring> pPath(reinterpret_cast<std::wstring*>(_lParam));
			if (pPath) { pState->receive_path(std::move(*pPath)); }
			return(0);
		}
		if (_uMessage == WM_TIMER && _wParam == MAINTENANCE_TIMER_ID)
		{
			pState->pOwner->RunAutomaticMaintenance();
			return(0);
		}
		if (_uMessage == WM_TIMER && pState->fire_draft_timer(_wParam)) { return(0); }
		return(::DefWindowProcW(_hWnd, _uMessage, _wParam, _lParam));
	}

	bool list_eligible_documents(
		std::vector<pynote::core::domain::S_DOCUMENT>* _pDocuments,
		std::set<std::string>* _pEligible)
	{
		if (Repositories->ListDocuments(_pDocuments) != pynote::core::storage::E_REPO_RESULT::Ok) { return(false); }
		_pEligible->clear();
		for (const auto& Document : *_pDocuments)
		{
			if (!Document.nArchivedAtUs && !Document.nTrashedAtUs) { _pEligible->insert(Document.sId); }
		}
		return(true);
	}

	// 소유 문서 집합이다. 창이 문서를 바꿀 때마다 RebindWindowDocument 로 등록을 맞춘다.
	std::set<std::string> collect_owned_documents(
		std::optional<pynote::core::application::WINDOW_TOKEN> _Exclude) const
	{
		std::set<std::string> Owned;
		for (const auto& Window : Registry.Snapshot())
		{
			if (_Exclude && Window.Token == *_Exclude) { continue; }
			if (Window.sDocumentId) { Owned.insert(*Window.sDocumentId); }
		}
		return(Owned);
	}

	// 원본 _create_page 의 문서 자격 조건(main_window.py:472~478) - 있고 보관·휴지통이 아니다.
	bool is_openable(const std::string& _sDocumentId)
	{
		return(pynote::shell::ClassifyDocumentChange(*Repositories, _sDocumentId) ==
			pynote::shell::E_DOCUMENT_CHANGE::Alive);
	}

	C_MAIN* find_window(pynote::core::application::WINDOW_TOKEN _Token)
	{
		const auto it = Windows.find(_Token);
		return(it == Windows.end() ? nullptr : it->second.get());
	}

	std::optional<std::string> choose_document(
		const std::vector<pynote::core::domain::S_DOCUMENT>& _Documents,
		std::optional<pynote::core::application::WINDOW_TOKEN> _Exclude = std::nullopt)
	{
		const std::set<std::string> Owned = this->collect_owned_documents(_Exclude);
		std::vector<pynote::core::application::S_RESTORABLE_DOCUMENT> Candidates;
		for (const auto& Document : _Documents)
		{
			if (!Document.nArchivedAtUs && !Document.nTrashedAtUs)
			{
				Candidates.push_back({ Document.sId, Document.nUpdatedAtUs, Document.nCreatedAtUs });
			}
		}
		return(pynote::core::application::ChooseRecentUnownedDocument(Candidates, Owned));
	}

	bool create_document(std::string* _psDocumentId, std::string* _psTitle)
	{
		pynote::core::application::C_DOCUMENT_SERVICE DocumentService(
			Database, *Repositories, []() { return(now_us()); },
			[this]() { return(this->make_identity("document")); });
		pynote::core::domain::S_DOCUMENT Document;
		if (DocumentService.CreateDocument(std::nullopt, &Document) !=
			pynote::core::application::E_DOCUMENT_RESULT::Ok) { return(false); }
		*_psDocumentId = Document.sId;
		*_psTitle = Document.sTitle;
		// 발행 트리거 - 빈 DB 문서 생성 경로(PLAN-W3-0043).
		pOwner->PublishDocumentChange(Document.sId);
		return(true);
	}

	std::string document_title(const std::string& _sDocumentId)
	{
		pynote::core::domain::S_DOCUMENT Document;
		if (Repositories->GetDocument(_sDocumentId, &Document) != pynote::core::storage::E_REPO_RESULT::Ok)
		{
			return(_sDocumentId);
		}
		return(Document.sTitle);
	}

	bool create_native_window(
		const std::string& _sWorkspaceId, const std::string& _sDocumentId, bool _bDeleteRecordOnFailure,
		pynote::core::application::WINDOW_TOKEN* _pToken = nullptr)
	{
		const std::string sGeometryKey = pynote::shell::WindowGeometryKey(_sWorkspaceId);
		if (sGeometryKey.empty()) { return(false); }
		const bool bFirstGeometry = !bGeometryMigrationAttempted;
		if (bFirstGeometry)
		{
			bGeometryMigrationAttempted = true;
			std::vector<std::uint8_t> TargetBytes;
			std::vector<std::uint8_t> LegacyBytes;
			pynote::shell::S_WINDOW_GEOMETRY TargetGeometry;
			const bool bTargetExists = Settings.GetBytes(sGeometryKey, &TargetBytes);
			const bool bTargetValid = bTargetExists &&
				pynote::shell::DecodeWindowGeometry(TargetBytes, &TargetGeometry);
			if (bTargetExists && !bTargetValid && Settings.GetBytes("window/geometry", &LegacyBytes))
			{
				if (!Settings.Remove(sGeometryKey)) { return(false); }
			}
			if (!Settings.MigrateBytes("window/geometry", sGeometryKey)) { return(false); }
		}
		const auto Token = Registry.Register(_sWorkspaceId, _sDocumentId);
		if (Token == 0) { return(false); }
		auto Window = std::make_shared<C_MAIN>();
		Windows.emplace(Token, Window);
		// 창 제목은 seam 조립기 출력 축자다(CAP-FI-015). 빈 제목은 nullopt 로 넘겨야
		// 조립기의 "문서 없음 = pyNote" 계약이 성립한다(engaged 빈 문자열이면 " — pyNote").
		std::optional<std::wstring> sDocumentTitle;
		{
			std::wstring sRaw = wide(this->document_title(_sDocumentId));
			if (!sRaw.empty()) { sDocumentTitle = std::move(sRaw); }
		}
		const std::wstring sTitle = pynote::shell::ComposeWindowTitle(sDocumentTitle);
		if (Window->Init(
			hInstance, pOwner, Token, _sWorkspaceId, _sDocumentId, sTitle, bFirstGeometry))
		{
			// 가져오기 대화 상자 중에 생긴 창(두 번째 실행의 파일 열기 등)도 입력을 받지 않는다.
			if (pImportDialog) { pImportDialog->Block(Window->m_hWnd); }
			if (_pToken) { *_pToken = Token; }
			return(true);
		}
		Registry.ReleaseOwnership(Token);
		Registry.Retire(Token);
		Windows.erase(Token);
		if (_bDeleteRecordOnFailure) { Repositories->DeleteWorkspaceWindow(_sWorkspaceId); }
		return(false);
	}

	// 원본 _protect_windows_quietly(app.py:652) - 앱 주도 창 전환(새 창 create_window:560, 소유 창 활성화
	// :578/594/621) 전에 생존 창 전부의 최신 초안 보호를 비차단으로 시도한다. 실패는 기록만 하고
	// 전환을 막지 않는다(CAP-FI-016 "살아 있는 초안을 보호한 뒤 창을 하나 더 만든다").
	void protect_windows_quietly()
	{
		for (const auto& Entry : Windows)
		{
			bool bProtected = false;
			try { bProtected = Entry.second && Entry.second->Protect(); }
			catch (...) { bProtected = false; }
			if (!bProtected)
			{
				DBGPRINT(L"앱 주도 전환 전 창의 recovery draft 보호에 실패했습니다");
			}
		}
	}

	bool create_new_window(
		const std::optional<std::string>& _sInitialDocumentId = std::nullopt,
		std::string* _psDocumentId = nullptr,
		pynote::core::application::WINDOW_TOKEN* _pToken = nullptr)
	{
		if (!bAcceptNewWindows.load() || !Lifecycle.AcceptsNewWindows()) { return(false); }
		this->protect_windows_quietly();
		std::vector<pynote::core::domain::S_DOCUMENT> Documents;
		std::set<std::string> Eligible;
		if (!this->list_eligible_documents(&Documents, &Eligible)) { return(false); }
		std::optional<std::string> DocumentId;
		if (_sInitialDocumentId && Eligible.contains(*_sInitialDocumentId) &&
			Registry.CanRegisterDocument(*_sInitialDocumentId))
		{
			DocumentId = _sInitialDocumentId;
		}
		else { DocumentId = this->choose_document(Documents); }
		std::string sCreatedTitle;
		if (!DocumentId)
		{
			std::string sCreatedId;
			if (!this->create_document(&sCreatedId, &sCreatedTitle)) { return(false); }
			DocumentId = std::move(sCreatedId);
		}
		const std::string sWorkspaceId = this->make_identity("window");
		pynote::core::domain::S_WORKSPACE_WINDOW Saved;
		if (Repositories->SaveWorkspaceWindow(sWorkspaceId, { *DocumentId }, DocumentId, &Saved) !=
			pynote::core::storage::E_REPO_RESULT::Ok)
		{
			return(false);
		}
		if (!this->create_native_window(sWorkspaceId, *DocumentId, true, _pToken)) { return(false); }
		if (_psDocumentId) { *_psDocumentId = *DocumentId; }
		return(true);
	}

	bool restore_windows()
	{
		std::vector<pynote::core::domain::S_DOCUMENT> Documents;
		std::set<std::string> Eligible;
		if (!this->list_eligible_documents(&Documents, &Eligible)) { return(false); }
		std::vector<pynote::core::domain::S_WORKSPACE_WINDOW> Records;
		if (Repositories->ListWorkspaceWindows(&Records) != pynote::core::storage::E_REPO_RESULT::Ok) { return(false); }
		if (Records.empty()) { return(this->create_new_window()); }

		const auto Plan = pynote::core::application::BuildWorkspaceRestorePlan(Records, Eligible);
		for (const auto& Entry : Plan)
		{
			std::optional<std::string> DocumentId = Entry.Workspace.sActiveDocumentId;
			if (!DocumentId) { DocumentId = this->choose_document(Documents); }
			if (!DocumentId)
			{
				std::string sTitle;
				std::string sCreatedId;
				if (!this->create_document(&sCreatedId, &sTitle)) { return(false); }
				DocumentId = std::move(sCreatedId);
				pynote::core::domain::S_DOCUMENT Created;
				if (Repositories->GetDocument(*DocumentId, &Created) == pynote::core::storage::E_REPO_RESULT::Ok)
				{
					Documents.push_back(std::move(Created));
				}
			}
			if (Entry.bNeedsRewrite || Entry.Workspace.sActiveDocumentId != DocumentId)
			{
				pynote::core::domain::S_WORKSPACE_WINDOW Saved;
				if (Repositories->SaveWorkspaceWindow(Entry.Workspace.sWindowId, { *DocumentId }, DocumentId, &Saved) !=
					pynote::core::storage::E_REPO_RESULT::Ok)
				{
					return(false);
				}
			}
			if (!this->create_native_window(Entry.Workspace.sWindowId, *DocumentId, false)) { return(false); }
		}
		return(!Windows.empty());
	}

	// 원본 _resolve_startup_recovery(app.py:978~1010): 창을 복원하기 전에 남은 초안마다 한 번 묻는다.
	// 저장소 실패는 원본의 예외처럼 기동을 닫는다.
	bool resolve_startup_recovery()
	{
		namespace app = pynote::core::application;
		Recovery.Prompt = Services.AskRecovery;
		if (!Recovery.Prompt) { return(true); }
		const auto Found = DraftCoordinator->RecoveryCandidates();
		if (Found.eOutcome != app::E_DRAFT_OUTCOME::Ok) { return(false); }
		for (const auto& Candidate : Found.Candidates)
		{
			const auto eChoice = Recovery.Prompt(nullptr, Candidate, C_DOCUMENT_PAGE::E_RECOVERY_CONTEXT::Startup);
			const auto& sCardId = Candidate.Draft.sCardId;
			if (eChoice == app::E_DRAFT_DISPOSITION::Discard)
			{
				if (DraftCoordinator->ResolveCandidate(Candidate.Draft.sId, eChoice).eOutcome !=
					app::E_DRAFT_OUTCOME::Ok) { return(false); }
			}
			else if (eChoice == app::E_DRAFT_DISPOSITION::Recover)
			{
				Recovered.push_back(Candidate);
				if (sCardId) { Recovery.Dispositions[*sCardId] = eChoice; }
			}
			else if (sCardId) { Recovery.LaterCardIds.insert(*sCardId); }
		}
		return(true);
	}

	// 원본 _resume_recoveries(app.py:1012~1050): 복구를 고른 문서마다 소유 창(없으면 새 창)에서
	// 표시 카드를 연다. 실패한 문서는 건너뛰며 초안은 남는다.
	void resume_recoveries()
	{
		if (Recovered.empty()) { return; }
		std::vector<std::pair<std::string, std::optional<std::string>>> Opened;
		for (const auto& Entry : Windows)
		{
			if (const auto& sDocumentId = Entry.second->DocumentId())
			{
				Opened.emplace_back(*sDocumentId, Entry.second->DocumentPage().EditorCardId());
			}
		}
		std::vector<pynote::core::domain::S_DOCUMENT> Documents;
		std::set<std::string> Eligible;
		if (!this->list_eligible_documents(&Documents, &Eligible)) { return; }
		for (const auto& Plan : pynote::core::application::C_DRAFT_COORDINATOR::BuildRecoveryPlans(Recovered, Opened))
		{
			if (!Eligible.contains(Plan.sDocumentId)) { continue; }
			pynote::core::application::WINDOW_TOKEN Token = 0;
			const auto itOwner = DocumentWindows.find(Plan.sDocumentId);
			if (itOwner != DocumentWindows.end()) { Token = itOwner->second; }
			else if (!this->create_new_window(Plan.sDocumentId, nullptr, &Token) ||
				!this->refresh_document_mapping()) { continue; }
			C_MAIN* pWindow = this->find_window(Token);
			if (!pWindow || pWindow->DocumentId() != Plan.sDocumentId) { continue; }
			// 그 창의 편집기에 이미 후보 카드가 열려 있으면 그대로 둔다.
			const auto Current = pWindow->DocumentPage().EditorCardId();
			if (Current && (*Current == Plan.sDisplayCardId || std::find(Plan.DeferredCardIds.begin(),
				Plan.DeferredCardIds.end(), *Current) != Plan.DeferredCardIds.end())) { continue; }
			if (!pWindow->DocumentPage().ResumeRecoveryCard(Plan.sDisplayCardId))
			{
				DBGPRINT(L"복구 카드를 열지 못했습니다. 초안은 보존합니다");
			}
		}
		Recovered.clear();
	}

	pynote::core::application::S_WINDOW_LIFECYCLE_PARTICIPANT participant(
		pynote::core::application::WINDOW_TOKEN _Token, bool _bReportSaveFailure = false)
	{
		return {
			_Token,
			[this, _Token]() {
				const auto it = Windows.find(_Token);
				if (it == Windows.end()) { return(false); }
				if (it->second->Protect()) { return(true); }
				// 원본 protect_open_pages. 조합 중이라 거부된 것이면 상자가 초점을 가져가며 조합이
				// 끝나므로 다음 닫기는 통과한다.
				if (Services.ShowMessage)
				{
					Services.ShowMessage(it->second->m_hWnd, L"초안 보호 실패",
						L"종료 전 recovery draft를 보호하지 못했습니다. 편집 내용을 확인한 뒤 다시 시도하세요.",
						MB_ICONERROR);
				}
				return(false);
			},
			[this, _Token]() {
				const auto it = Windows.find(_Token);
				return(it == Windows.end() ? pynote::core::application::E_LEAVE_RESULT::Denied : it->second->RequestLeave());
			},
			[this, _Token, _bReportSaveFailure]() {
				const auto it = Windows.find(_Token);
				if (it == Windows.end()) { return(false); }
				Database.SetLastError({});
				if (it->second->PersistState()) { return(true); }
				// 원본 closeEvent(main_window.py:445~448) - 창 닫기만 알린다(앱 종료 갈래는 상자가 없다).
				if (_bReportSaveFailure && Services.ShowMessage)
				{
					std::wstring sReason = error_text(Database.LastError());
					if (sReason.empty()) { sReason = L"작업 공간 상태나 창 위치를 저장하지 못했습니다."; }
					Services.ShowMessage(it->second->m_hWnd, L"작업 상태 저장 실패", sReason, MB_ICONERROR);
				}
				return(false);
			},
			[this, _Token]() {
				const auto it = Windows.find(_Token);
				if (it == Windows.end()) { return(true); }
				// 원본 closeEvent·can_quit_application: 깨끗한 빈 카드를 정리한 뒤 페이지를 내린다.
				it->second->CleanupEmptyCardBeforeExit();
				return(it->second->Cleanup());
			},
			[this, _Token]() {
				// 원본 handle_window_close(app.py:817~828): 승인 뒤에도 다른 창이 남아 있고 종료 중이
				// 아닐 때만 복원 행과 geometry 를 지운다. 닫는 창은 아직 살아 있다.
				// 마지막 창이면 가져오기를 먼저 접는다(원본 import_controller.begin_shutdown).
				if (!bSessionEnding && this->live_window_count() <= 1) { this->begin_import_shutdown(); }
				if (bSessionEnding || this->live_window_count() <= 1) { return; }
				for (const auto& Window : Registry.Snapshot())
				{
					if (Window.Token == _Token)
					{
						const std::string sGeometryKey = pynote::shell::WindowGeometryKey(Window.sWorkspaceId);
						if (Repositories->DeleteWorkspaceWindow(Window.sWorkspaceId) !=
							pynote::core::storage::E_REPO_RESULT::Ok)
						{
							DBGPRINT(L"복원 행 삭제 실패");
						}
						if (sGeometryKey.empty() || !Settings.Remove(sGeometryKey) || !Settings.Sync())
						{
							DBGPRINT(L"창 geometry 삭제 실패");
						}
						break;
					}
				}
			},
			[this, _Token]() { Registry.ReleaseOwnership(_Token); },
			[this, _Token]() {
				const auto it = Windows.find(_Token);
				if (it != Windows.end()) { it->second->DestroyNative(); }
			},
		};
	}

	// 원본 _refresh_document_mapping(app.py:850~857) 의 하드 불변식이다. 한 문서가
	// 두 창에 열려 있으면 조용히 무시하지 않고 실패로 돌려준다.
	bool refresh_document_mapping()
	{
		DocumentWindows.clear();
		bool bOk = true;
		for (const auto& Window : Registry.Snapshot())
		{
			const auto it = Windows.find(Window.Token);
			if (it == Windows.end() || !it->second) { continue; }
			const auto& sDocumentId = it->second->DocumentId();
			if (!sDocumentId) { continue; }
			if (!DocumentWindows.emplace(*sDocumentId, Window.Token).second)
			{
				DBGPRINT(L"문서가 둘 이상의 창에 열렸습니다");
				bOk = false;
			}
		}
		return(bOk);
	}

	// 원본의 _protect_windows_quietly() + _activate_window() 짝이다.
	bool activate_window(pynote::core::application::WINDOW_TOKEN _Token)
	{
		const C_MAIN* pWindow = this->find_window(_Token);
		if (!pWindow || !::IsWindow(pWindow->m_hWnd)) { return(false); }
		this->protect_windows_quietly();
		if (Services.BringToFront) { Services.BringToFront(pWindow->m_hWnd); }
		return(Registry.Activate(_Token));
	}

	// 원본 _report_path_open_failure 의 부모 규칙(app.py:709) - 첫 번째 살아 있는 창이고
	// 없으면 무부모다.
	HWND dialog_parent()
	{
		for (const auto& Window : Registry.Snapshot())
		{
			const auto it = Windows.find(Window.Token);
			if (it != Windows.end() && it->second && ::IsWindow(it->second->m_hWnd))
			{
				return(it->second->m_hWnd);
			}
		}
		return(nullptr);
	}

	void show_message(const std::wstring& _sTitle, const std::wstring& _sText, UINT _nIcon)
	{
		if (Services.ShowMessage) { Services.ShowMessage(this->dialog_parent(), _sTitle, _sText, _nIcon); }
	}

	// 원본 _binding_owner_window(app.py) - 결속 경로를 가진 카드의 문서를 이미 연 창이다.
	std::optional<pynote::core::application::WINDOW_TOKEN> binding_owner_window(const std::string& _sPathKey)
	{
		pynote::core::domain::S_FILE_BINDING Binding;
		pynote::core::domain::S_CARD Card;
		if (Repositories->FindActiveBindingByPath(_sPathKey, &Binding) != pynote::core::storage::E_REPO_RESULT::Ok ||
			Repositories->GetCard(Binding.sCardId, &Card) != pynote::core::storage::E_REPO_RESULT::Ok ||
			!this->refresh_document_mapping())
		{
			return(std::nullopt);
		}
		const auto itOwner = DocumentWindows.find(Card.sDocumentId);
		if (itOwner == DocumentWindows.end()) { return(std::nullopt); }
		return(itOwner->second);
	}

	// open_path 가 상자를 띄운 동안 닫힌 창의 객체(와 마지막 창 뒤의 마무리)를 남겨 둔다. 상자는
	// 메시지를 돌리므로 그 사이 창 닫기·종료가 오면 열기 도중의 객체가 해제될 수 있다.
	struct S_RETIRE_HOLD
	{
		S_STATE& State;
		explicit S_RETIRE_HOLD(S_STATE& _State) : State(_State) { ++State.nRetireHold; }
		~S_RETIRE_HOLD()
		{
			if (--State.nRetireHold == 0 && !State.PendingRetirements.empty() && ::IsWindow(State.hDispatcher))
			{
				::PostMessageW(State.hDispatcher, WM_NOTEEX_RETIRE_WINDOWS, 0, 0);
			}
		}
		S_RETIRE_HOLD(const S_RETIRE_HOLD&) = delete;
		S_RETIRE_HOLD& operator=(const S_RETIRE_HOLD&) = delete;
	};

	// 원본 open_path(app.py:657~683) - 기동 인자·두 번째 실행이 넘긴 경로를 연다. 열기 자체는 창의
	// OpenFilePath(원본 open_file_path)가 한다.
	bool open_path(const std::wstring& _sPath)
	{
		if (!Repositories || _sPath.empty()) { return(false); }
		std::string sResolved;
		std::string sPathKey;
		if (!pynote::platform::ResolveBindingPath(utf8(_sPath), &sResolved, &sPathKey)) { return(false); }
		pynote::core::domain::S_FILE_BINDING Binding;
		const auto eFound = Repositories->FindActiveBindingByPath(sPathKey, &Binding);
		if (eFound != pynote::core::storage::E_REPO_RESULT::Ok &&
			eFound != pynote::core::storage::E_REPO_RESULT::NotFound)
		{
			return(false);
		}
		pynote::core::application::WINDOW_TOKEN Target = 0;
		bool bCreatedHere = false;
		if (eFound == pynote::core::storage::E_REPO_RESULT::NotFound)
		{
			// 부재 경로·디렉터리는 알리고 창을 만들지 않는다(원본 _report_path_open_failure).
			std::error_code FileError;
			if (!std::filesystem::is_regular_file(_sPath, FileError))
			{
				std::error_code DirectoryError;
				const bool bDirectory = std::filesystem::is_directory(_sPath, DirectoryError);
				this->show_message(L"파일 열기", std::filesystem::path(_sPath).filename().native() +
					(bDirectory ? L": 디렉터리는 열 수 없습니다." : L": 파일을 찾을 수 없습니다."), MB_ICONWARNING);
				return(false);
			}
			if (!this->create_new_window(std::nullopt, nullptr, &Target)) { return(false); }
			bCreatedHere = true;
		}
		else if (const auto Owner = this->binding_owner_window(sPathKey)) { Target = *Owner; }
		else
		{
			// 원본 _window_for_request - 마지막 창이고 없으면 새로 만든다.
			for (const auto& Window : Registry.Snapshot())
			{
				const C_MAIN* pWindow = this->find_window(Window.Token);
				if (pWindow && ::IsWindow(pWindow->m_hWnd)) { Target = Window.Token; }
			}
			if (Target == 0 && !this->create_new_window(std::nullopt, nullptr, &Target)) { return(false); }
		}

		const S_RETIRE_HOLD Hold(*this);
		C_MAIN* pTarget = this->find_window(Target);
		if (!pTarget) { return(false); }
		if (!pTarget->OpenFilePath(_sPath))
		{
			// 이 요청이 만든 창은 회수한다. 마지막 창이면 종료 절차로 들어가므로 남긴다.
			if (bCreatedHere && ::IsWindow(pTarget->m_hWnd) && this->live_window_count() > 1)
			{
				pOwner->RequestCloseWindow(Target);
			}
			return(false);
		}
		// 결속 카드 라우팅이 소유 창을 옮길 수 있어 열기 뒤에 다시 조회한다. 활성화가 창들의
		// 초안 보호를 함께 한다.
		return(this->activate_window(this->binding_owner_window(sPathKey).value_or(Target)));
	}

	// 원본 _prepare_window_for_input(app.py:860~) - 열 수 있는 문서가 없으면 만든다.
	std::optional<std::string> choose_refill_document(
		pynote::core::application::WINDOW_TOKEN _Token)
	{
		std::vector<pynote::core::domain::S_DOCUMENT> Documents;
		if (Repositories->ListDocuments(&Documents) != pynote::core::storage::E_REPO_RESULT::Ok)
		{
			return(std::nullopt);
		}
		if (auto Chosen = this->choose_document(Documents, _Token)) { return(Chosen); }
		std::string sCreatedId;
		std::string sCreatedTitle;
		if (!this->create_document(&sCreatedId, &sCreatedTitle)) { return(std::nullopt); }
		return(sCreatedId);
	}

	// 원본 _report_maintenance_failure(app.py:979~982). 부모는 첫 번째 살아 있는 창이고
	// 없으면 무부모다. 실패해도 프로세스는 계속 산다.
	void report_maintenance_failure(const std::string& _sError)
	{
		const std::wstring sMessage =
			L"자동 백업 전 DB 무결성 검사 또는 백업에 실패했습니다: " + error_text(_sError);
		DBGPRINT(L"%s", sMessage.c_str());
		this->show_message(L"자동 백업 실패", sMessage, MB_ICONERROR);
	}

	// ---- 파일 가져오기(원본 WindowManager 의 import_controller 와 라우터, app.py) ----
	// 원본의 요청 창 ID 는 작업 공간 ID 다. 닫혀 사라진 창은 없다.
	C_MAIN* window_for_workspace(const std::string& _sWorkspaceId)
	{
		for (const auto& Entry : Windows)
		{
			if (Entry.second && Entry.second->WorkspaceId() == _sWorkspaceId && ::IsWindow(Entry.second->m_hWnd))
			{
				return(Entry.second.get());
			}
		}
		return(nullptr);
	}

	bool create_imports()
	{
		namespace app = pynote::core::application;
		if (!ImportHost.Initialize(hInstance)) { return(false); }
		app::S_IMPORT_CONTROLLER_PORTS Ports;
		Ports.Reader = &pynote::platform::ReadFileBounded;
		Ports.Creator = app::MakeImportCardsCreator(*CardService, Database, ParagraphParser);
		Ports.CompletionRouter = [this](const std::string& _sRequestWindowId,
			const std::vector<pynote::core::domain::S_CARD>& _Cards)
		{
			this->route_import_completed(_sRequestWindowId, _Cards);
		};
		Ports.FailureRouter = [this](const std::string& _sRequestWindowId, const std::string& _sMessage)
		{
			this->route_import_failure(_sRequestWindowId, _sMessage);
		};
		Ports.TaskRunner = ImportHost.TaskRunner();
		Ports.OwnerPoster = ImportHost.OwnerPoster();
		Ports.Log = &write_import_log;
		ImportController = std::make_unique<app::C_IMPORT_CONTROLLER>(ImportPipeline, std::move(Ports));
		return(true);
	}

	// 원본 _route_import_completed: 버스로 발행하고, 요청 창이 그 문서를 보고 있으면 마지막 카드를
	// 드러낸다. 필터에 가려 행이 없으면 발행 전의 선택과 스크롤을 되돌린다.
	void route_import_completed(const std::string& _sRequestWindowId,
		const std::vector<pynote::core::domain::S_CARD>& _Cards)
	{
		const std::string sDocumentId = _Cards.back().sDocumentId;
		const std::string sCardId = _Cards.back().sId;
		C_MAIN* pRequester = this->window_for_workspace(_sRequestWindowId);
		std::optional<C_DOCUMENT_PAGE::S_VIEW_STATE> Previous;
		if (pRequester && pRequester->DocumentId() == sDocumentId)
		{
			Previous = pRequester->DocumentPage().ViewState();
		}
		pOwner->PublishDocumentChange(sDocumentId);
		if (!Previous) { return; }
		// 원본은 발행 뒤에도 같은 창이 같은 문서를 보고 있을 때만 드러내거나 되돌린다.
		if (this->window_for_workspace(_sRequestWindowId) != pRequester || pRequester->DocumentId() != sDocumentId)
		{
			return;
		}
		C_DOCUMENT_PAGE& Page = pRequester->DocumentPage();
		if (!Page.RevealCreatedCard(sCardId)) { Page.RestoreView(*Previous); }
	}

	// 원본 _route_import_failure: 살아 있는 요청 창에만 상자를 띄운다.
	void route_import_failure(const std::string& _sRequestWindowId, const std::string& _sMessage)
	{
		const C_MAIN* pRequester = this->window_for_workspace(_sRequestWindowId);
		if (!pRequester)
		{
			DBGPRINT(L"닫힌 요청 창의 가져오기 실패를 기록합니다: window=%s, error=%s",
				wide(_sRequestWindowId).c_str(), error_text(_sMessage).c_str());
			return;
		}
		if (Services.ShowMessage)
		{
			Services.ShowMessage(pRequester->m_hWnd, L"가져오기 실패", error_text(_sMessage), MB_ICONERROR);
		}
	}

	// 원본 ImportController.begin_shutdown - 신규 요청과 DB 확정 전의 준비 결과를 버린다.
	void begin_import_shutdown() noexcept
	{
		if (ImportController) { ImportController->BeginShutdown(); }
	}

	void stop_maintenance_timer()
	{
		if (!bMaintenanceTimerActive) { return; }
		if (::IsWindow(hDispatcher)) { ::KillTimer(hDispatcher, MAINTENANCE_TIMER_ID); }
		bMaintenanceTimerActive = false;
	}

	void finalize_for_loop_exit()
	{
		if (bRuntimeFinalized) { return; }
		this->stop_maintenance_timer();
		bAcceptNewWindows.store(false);
		Instance.SetNewWindowHandler({});
		Instance.SetOpenFileHandler({});
		BrushCache.Shutdown();
		TextEngine.Shutdown();
		D2DDevice.Shutdown();
		bD2DInitialized = false;
		SearchDialog.Destroy();
		SaveCoordinator.reset();
		this->stop_draft_timers();
		DraftCoordinator.reset();
		DraftStore.reset();
		CardService.reset();
		QuickCheck.reset();
		BackupManager.reset();
		Repositories.reset();
		Database.Close();
		Instance.Close();
		bRuntimeFinalized = true;
		::PostQuitMessage(0);
	}

	void retire_pending()
	{
		// 붙잡는 동안은 미룬다. 마지막 S_RETIRE_HOLD 가 다시 싣는다.
		if (nRetireHold > 0) { return; }
		const auto Pending = std::exchange(PendingRetirements, {});
		for (const auto Token : Pending)
		{
			if (!Registry.Retire(Token)) { continue; }
			Windows.erase(Token);
		}
		if (Registry.Size() == 0) { this->finalize_for_loop_exit(); }
	}
};

CApplication::CApplication(S_APPLICATION_SERVICES _Services)
	: m_pState(std::make_unique<S_STATE>(std::move(_Services)))
{
	m_pState->pOwner = this;
}

CApplication::~CApplication()
{
	this->Shutdown();
}

CApplication::E_INITIALIZE_RESULT CApplication::Initialize(
	HINSTANCE _hInstance, const pynote::platform::S_WIN32_STARTUP_OPTIONS& _Options)
{
	// 빈 뿌리는 HKCU 자체를 연다.
	if (m_pState->Services.sSettingsRegistryRoot.empty()) { return(E_INITIALIZE_RESULT::Failure); }
	m_pState->hInstance = _hInstance;
	const auto eAcquire = m_pState->Instance.Acquire(_Options.sDatabasePath, _Options.Paths);
	if (eAcquire == pynote::platform::C_WIN32_SINGLE_INSTANCE::E_ACQUIRE_RESULT::SecondaryNotified)
	{
		return(E_INITIALIZE_RESULT::SecondaryNotified);
	}
	if (eAcquire != pynote::platform::C_WIN32_SINGLE_INSTANCE::E_ACQUIRE_RESULT::Primary)
	{
		return(E_INITIALIZE_RESULT::Failure);
	}
	if (!m_pState->Settings.Initialize() || !m_pState->initialize_storage(_Options.sDatabasePath))
	{
		this->Shutdown();
		return(E_INITIALIZE_RESULT::Failure);
	}
	if (!g_pLog) { g_pLog = new dk::C_LOG(L"log-NoteEx"); }
	m_pState->Module.Init(nullptr, _hInstance);
	// 카드 드래그 앤 드롭(RegisterDragDrop·DoDragDrop)은 OLE 아파트를 요구한다. 프로세스에
	// 한 번만 걸고 편집면 RichEdit 이 살아 있는 동안 유지한다(W4 S4 spec §3.7.1).
	::OleInitialize(nullptr);
	m_pState->Module.AddMessageLoop(&m_pState->MessageLoop);
	m_pState->bModuleInitialized = true;
	const auto Accelerators = C_MAIN::RuntimeAccelerators();
	m_pState->hAccelerator = ::CreateAcceleratorTableW(
		const_cast<LPACCEL>(Accelerators.data()), static_cast<int>(Accelerators.size()));
	if (!m_pState->hAccelerator)
	{
		this->Shutdown();
		return(E_INITIALIZE_RESULT::Failure);
	}
	m_pState->MessageLoop.AddMessageFilter(m_pState.get());
	m_pState->bMessageFilterRegistered = true;
	if (!m_pState->D2DDevice.Initialize())
	{
		this->Shutdown();
		return(E_INITIALIZE_RESULT::Failure);
	}
	m_pState->BrushCache.Initialize(&m_pState->D2DDevice);
	m_pState->TextEngine.Initialize(&m_pState->D2DDevice);
	m_pState->bD2DInitialized = true;
	if (!m_pState->create_dispatcher())
	{
		this->Shutdown();
		return(E_INITIALIZE_RESULT::Failure);
	}
	if (!m_pState->create_imports())
	{
		this->Shutdown();
		return(E_INITIALIZE_RESULT::Failure);
	}
	m_pState->bAcceptNewWindows.store(true);
	// 순수 seam 은 전역 로거에 닿지 못한다 - 구독자 실패를 남길 자리를 여기서 준다.
	m_pState->ChangeBus.SetErrorSink(
		[](const std::string&) { DBGPRINT(L"문서 변경 구독자가 실패했습니다"); });
	// 복구 처분을 창보다 먼저 정한다(원본 restore_windows 의 순서).
	if (!m_pState->resolve_startup_recovery() || !m_pState->restore_windows())
	{
		this->Shutdown();
		return(E_INITIALIZE_RESULT::Failure);
	}
	if (!m_pState->refresh_document_mapping())
	{
		this->Shutdown();
		return(E_INITIALIZE_RESULT::Failure);
	}
	m_pState->resume_recoveries();
	// 복원 창 → 자동 유지보수(원본 restore_windows 끝의 start_automatic_maintenance, app.py:584) →
	// 기동 경로(app.py:1228~1231) 순이다. 검사·백업 전의 DB 에 기동 파일을 적지 않는다. 경로는
	// 작업 공간을 대체하지 않는다.
	this->StartAutomaticMaintenance();
	for (const std::wstring& sPath : _Options.Paths) { m_pState->open_path(sPath); }
	m_pState->Instance.SetNewWindowHandler([State = m_pState.get()]() {
		if (State->bAcceptNewWindows.load() && ::IsWindow(State->hDispatcher))
		{
			::PostMessageW(State->hDispatcher, WM_NOTEEX_NEW_WINDOW, 0, 0);
		}
	});
	// 받을지는 UI 스레드가 정한다 - 파이프 스레드에서 버리면 질문 중에 온 경로가 닫기를 거절해도
	// 열리지 않는다.
	m_pState->Instance.SetOpenFileHandler([State = m_pState.get()](std::wstring _sPath) {
		State->post_path(std::move(_sPath));
	});
	return(E_INITIALIZE_RESULT::Primary);
}

int CApplication::Run()
{
	return(m_pState->bModuleInitialized ? m_pState->MessageLoop.Run() : 1);
}

void CApplication::Shutdown()
{
	if (!m_pState) { return; }
	m_pState->stop_maintenance_timer();
	m_pState->bAcceptNewWindows.store(false);
	m_pState->Instance.SetNewWindowHandler({});
	m_pState->Instance.SetOpenFileHandler({});
	// 원본 prepare_shutdown - 가져오기를 접고 실행 중인 읽기를 기다린다(원본 QThreadPool 대기).
	// 컨트롤러는 부수지 않는다 - 라우터가 띄운 상자 아래에서 올 수 있다.
	m_pState->begin_import_shutdown();
	m_pState->ImportHost.Destroy();
	for (auto& [Token, Window] : m_pState->Windows)
	{
		Window->Cleanup();
		Window->DestroyNative();
		m_pState->Registry.ReleaseOwnership(Token);
	}
	m_pState->Windows.clear();
	m_pState->stop_draft_timers();
	if (m_pState->hDispatcher)
	{
		::DestroyWindow(m_pState->hDispatcher);
		m_pState->hDispatcher = nullptr;
	}
	m_pState->SearchDialog.Destroy();
	if (m_pState->bD2DInitialized)
	{
		m_pState->BrushCache.Shutdown();
		m_pState->TextEngine.Shutdown();
		m_pState->D2DDevice.Shutdown();
		m_pState->bD2DInitialized = false;
	}
	m_pState->SaveCoordinator.reset();
	m_pState->DraftCoordinator.reset();
	m_pState->DraftStore.reset();
	m_pState->CardService.reset();
	m_pState->QuickCheck.reset();
	m_pState->BackupManager.reset();
	m_pState->Repositories.reset();
	m_pState->Database.Close();
	m_pState->Instance.Close();
	if (m_pState->bModuleInitialized)
	{
		if (m_pState->bMessageFilterRegistered)
		{
			m_pState->MessageLoop.RemoveMessageFilter(m_pState.get());
			m_pState->bMessageFilterRegistered = false;
		}
		m_pState->Module.RemoveMessageLoop();
		// Module.Term 바로 앞이다 - 픽스처 단위로 내리면 RichEdit 이 아직 쥔 개체 아래에서
		// OLE 를 걷게 된다(W4 S4 spec §3.7.1).
		::OleUninitialize();
		m_pState->Module.Term();
		m_pState->bModuleInitialized = false;
	}
	if (m_pState->hAccelerator)
	{
		::DestroyAcceleratorTable(m_pState->hAccelerator);
		m_pState->hAccelerator = nullptr;
	}
	if (g_pConfig) { delete g_pConfig; g_pConfig = nullptr; }
}

const S_APPLICATION_SERVICES& CApplication::Services() const noexcept { return(m_pState->Services); }

C_DOCUMENT_PAGE::S_RECOVERY_STATE* CApplication::RecoveryState() noexcept
{
	return(m_pState->Recovery.Prompt ? &m_pState->Recovery : nullptr);
}

std::vector<C_MAIN*> CApplication::Windows() const
{
	std::vector<C_MAIN*> Result;
	for (const auto& Window : m_pState->Registry.Snapshot())
	{
		if (C_MAIN* pWindow = m_pState->find_window(Window.Token)) { Result.push_back(pWindow); }
	}
	return(Result);
}

bool CApplication::MaintenanceTimerActive() const noexcept { return(m_pState->bMaintenanceTimerActive); }

const std::wstring& CApplication::DatabasePath() const noexcept { return(m_pState->sDatabaseFile); }

bool CApplication::CreateMainWindow(const std::optional<std::string>& _sInitialDocumentId)
{
	return(m_pState->create_new_window(_sInitialDocumentId));
}

bool CApplication::CreateDocumentInNewWindow()
{
	if (!m_pState->Repositories) { return(false); }
	std::string sDocumentId;
	std::string sTitle;
	if (!m_pState->create_document(&sDocumentId, &sTitle)) { return(false); }
	return(this->OpenDocumentInNewWindow(sDocumentId));
}

void CApplication::RequestCloseWindow(pynote::core::application::WINDOW_TOKEN _Token)
{
	if (!m_pState->Registry.Contains(_Token)) { return; }
	// 창이 하나뿐이면 승인되는 순간 프로그램이 끝난다 - 묻는 동안 새 창은 받지 않고 파일은 붙잡는다.
	const bool bAccepting = m_pState->bAcceptNewWindows.load();
	const bool bOnly = m_pState->live_window_count() == 1;
	if (bOnly)
	{
		m_pState->bAcceptNewWindows.store(false);
		++m_pState->nHoldDepth;
	}
	// 마지막 창인지는 원본처럼 승인 뒤에(DeleteRestoration) 정한다(app.py:817~822). lifecycle 에는
	// 늘 비마지막으로 넘긴다 - 질문 동안 다른 창이 닫혔을 수 있다.
	const bool bClosed = m_pState->Lifecycle.CloseWindow(m_pState->participant(_Token, true), false);
	if (bOnly) { --m_pState->nHoldDepth; }
	if (bClosed && m_pState->live_window_count() == 0)
	{
		m_pState->bAcceptNewWindows.store(false);
		m_pState->HeldPaths.clear();
	}
	else if (bOnly)
	{
		m_pState->bAcceptNewWindows.store(bAccepting);
		m_pState->release_held_paths();
	}
}

void CApplication::EndSession()
{
	if (m_pState->bSessionEnding) { return; }
	m_pState->bSessionEnding = true;
	m_pState->bAcceptNewWindows.store(false);
	m_pState->begin_import_shutdown();
	for (C_MAIN* pWindow : this->Windows())
	{
		if (::IsWindow(pWindow->m_hWnd) && !pWindow->PersistSessionState())
		{
			DBGPRINT(L"세션 종료 전 창 상태 저장에 실패했습니다");
		}
	}
}

std::vector<UINT_PTR> CApplication::PendingDraftTimers() const
{
	std::vector<UINT_PTR> Result;
	for (const auto& Entry : m_pState->DraftTimers) { Result.push_back(Entry.first); }
	return(Result);
}

void CApplication::RequestApplicationQuit()
{
	std::vector<pynote::core::application::S_WINDOW_LIFECYCLE_PARTICIPANT> Participants;
	for (const auto& Window : m_pState->Registry.Snapshot())
	{
		Participants.push_back(m_pState->participant(Window.Token));
	}
	if (Participants.empty()) { return; }
	const bool bAccepting = m_pState->bAcceptNewWindows.load();
	m_pState->bAcceptNewWindows.store(false);
	++m_pState->nHoldDepth;
	const bool bQuit = m_pState->Lifecycle.QuitApplication(Participants);
	--m_pState->nHoldDepth;
	if (bQuit)
	{
		m_pState->HeldPaths.clear();
		// 원본 aboutToQuit -> prepare_shutdown 의 begin_shutdown 이다.
		m_pState->begin_import_shutdown();
	}
	else
	{
		m_pState->bAcceptNewWindows.store(bAccepting);
		m_pState->release_held_paths();
	}
}

void CApplication::NotifyWindowActivated(pynote::core::application::WINDOW_TOKEN _Token)
{
	m_pState->Registry.Activate(_Token);
}

void CApplication::NotifyWindowNcDestroy(pynote::core::application::WINDOW_TOKEN _Token)
{
	if (!m_pState->Registry.Contains(_Token)) { return; }
	m_pState->Registry.ReleaseOwnership(_Token);
	if (std::find(m_pState->PendingRetirements.begin(), m_pState->PendingRetirements.end(), _Token) ==
		m_pState->PendingRetirements.end())
	{
		m_pState->PendingRetirements.push_back(_Token);
	}
	if (::IsWindow(m_pState->hDispatcher))
	{
		::PostMessageW(m_pState->hDispatcher, WM_NOTEEX_RETIRE_WINDOWS, 0, 0);
	}
}

pynote::shell::C_DOCUMENT_CHANGE_BUS& CApplication::ChangeBus()
{
	return(m_pState->ChangeBus);
}

void CApplication::ShowImportDialog(pynote::core::application::WINDOW_TOKEN _Requesting)
{
	const C_MAIN* pWindow = m_pState->find_window(_Requesting);
	if (!pWindow || !m_pState->ImportController) { return; }
	S_IMPORT_DIALOG_PORTS Ports;
	Ports.PickFile = [State = m_pState.get()](HWND _hOwner) -> std::optional<std::wstring>
	{
		const auto& Pick = State->Services.PickImportFile;
		return(Pick ? Pick(_hOwner) : std::nullopt);
	};
	Ports.ReportWarning = [State = m_pState.get()](
		HWND _hOwner, const std::wstring& _sTitle, const std::wstring& _sMessage)
	{
		if (State->Services.ShowMessage)
		{
			State->Services.ShowMessage(_hOwner, _sTitle, _sMessage, MB_ICONWARNING);
		}
	};
	// 창이 대화 상자 중에 파괴되면 대화 상자도 함께 닫혀 확정되지 않는다.
	const std::string sWorkspaceId = pWindow->WorkspaceId();
	pynote::shell::RunImportDialog(m_pState->hInstance, pWindow->m_hWnd, m_pState->ImportController.get(),
		sWorkspaceId, [pWindow]() { return(pWindow->DocumentId()); }, std::move(Ports),
		[State = m_pState.get()](C_IMPORT_DIALOG* _pDialog) { State->pImportDialog = _pDialog; });
}

pynote::core::application::C_IMPORT_CONTROLLER* CApplication::ImportController() const noexcept
{
	return(m_pState->ImportController.get());
}

bool CApplication::PublishDocumentChange(const std::string& _sDocumentId)
{
	if (_sDocumentId.empty()) { return(false); }
	// 원본 publish 2 단(app.py:672~675) - 동기 전파 뒤 소유 매핑 재계산이다.
	m_pState->ChangeBus.Publish(_sDocumentId);
	return(m_pState->refresh_document_mapping());
}

bool CApplication::OpenDocument(
	pynote::core::application::WINDOW_TOKEN _Requesting, const std::string& _sDocumentId)
{
	if (_sDocumentId.empty() || !m_pState->Registry.Contains(_Requesting)) { return(false); }
	if (!m_pState->refresh_document_mapping()) { return(false); }
	std::optional<pynote::core::application::WINDOW_TOKEN> Owner;
	const auto it = m_pState->DocumentWindows.find(_sDocumentId);
	if (it != m_pState->DocumentWindows.end()) { Owner = it->second; }
	const bool bOtherOwner = pynote::shell::ResolveOpenDocumentTarget(Owner, _Requesting) ==
		pynote::shell::E_OPEN_DOCUMENT_TARGET::ActivateOwner;
	C_MAIN* pTarget = m_pState->find_window(bOtherOwner ? *Owner : _Requesting);
	if (!pTarget) { return(false); }
	const bool bOpened = pTarget->OpenDocumentLocal(_sDocumentId);
	if (bOtherOwner) { return(m_pState->activate_window(*Owner)); }
	return(bOpened && m_pState->refresh_document_mapping());
}

bool CApplication::OpenDocumentInNewWindow(const std::string& _sDocumentId)
{
	if (_sDocumentId.empty() || !m_pState->refresh_document_mapping()) { return(false); }
	const auto it = m_pState->DocumentWindows.find(_sDocumentId);
	if (it != m_pState->DocumentWindows.end()) { return(m_pState->activate_window(it->second)); }
	// 보관·휴지통 문서로 창을 만들면 요청한 문서가 아니라 엉뚱한 문서가 든 창이 남는다.
	if (!m_pState->is_openable(_sDocumentId)) { return(false); }
	return(m_pState->create_new_window(_sDocumentId));
}

bool CApplication::OpenSearchResult(
	pynote::core::application::WINDOW_TOKEN _Requesting, const std::string& _sDocumentId,
	const std::optional<std::string>& _sCardId)
{
	if (!this->OpenDocument(_Requesting, _sDocumentId)) { return(false); }
	const auto it = m_pState->DocumentWindows.find(_sDocumentId);
	if (it == m_pState->DocumentWindows.end()) { return(false); }
	const auto Owner = it->second;
	if (!m_pState->activate_window(Owner)) { return(false); }
	if (!_sCardId) { return(true); }
	C_MAIN* pOwnerWindow = m_pState->find_window(Owner);
	return(pOwnerWindow && pOwnerWindow->OpenCard(*_sCardId));
}

bool CApplication::OpenPath(const std::wstring& _sPath)
{
	return(m_pState->open_path(_sPath));
}

bool CApplication::DestructivePreflight(const std::string& _sDocumentId)
{
	if (!m_pState->refresh_document_mapping()) { return(false); }
	const auto it = m_pState->DocumentWindows.find(_sDocumentId);
	if (it == m_pState->DocumentWindows.end()) { return(true); }
	C_MAIN* pOwnerWindow = m_pState->find_window(it->second);
	return(!pOwnerWindow || pOwnerWindow->ApproveDocumentLeave());
}

std::optional<std::string> CApplication::DocumentTitle(const std::string& _sDocumentId)
{
	if (_sDocumentId.empty() || !m_pState->Repositories) { return(std::nullopt); }
	pynote::core::domain::S_DOCUMENT Document;
	if (m_pState->Repositories->GetDocument(_sDocumentId, &Document) !=
		pynote::core::storage::E_REPO_RESULT::Ok)
	{
		return(std::nullopt);
	}
	return(Document.sTitle);
}

std::optional<std::string> CApplication::ChooseRefillDocument(
	pynote::core::application::WINDOW_TOKEN _Token)
{
	if (!m_pState->Repositories) { return(std::nullopt); }
	return(m_pState->choose_refill_document(_Token));
}

void CApplication::StartAutomaticMaintenance()
{
	// 원본 start_automatic_maintenance(app.py:470~475) - 이미 활성인 타이머면
	// 즉시 실행 없이 반환한다(멱등).
	if (m_pState->bMaintenanceTimerActive) { return; }
	if (!m_pState->DataPolicy || !::IsWindow(m_pState->hDispatcher)) { return; }
	this->RunAutomaticMaintenance();
	const std::int64_t nIntervalMs = pynote::shell::ClampMaintenanceIntervalMs(
		m_pState->DataPolicy->dBackupIntervalHours);
	if (nIntervalMs <= 0) { return; }
	if (::SetTimer(m_pState->hDispatcher, MAINTENANCE_TIMER_ID,
		static_cast<UINT>(nIntervalMs), nullptr) == 0)
	{
		DBGPRINT(L"자동 유지보수 타이머 등록에 실패했습니다");
		return;
	}
	m_pState->bMaintenanceTimerActive = true;
}

bool CApplication::RunAutomaticMaintenance()
{
	if (!m_pState->QuickCheck || !m_pState->BackupManager) { return(false); }
	// 원본 run_automatic_maintenance(app.py:477~487) - quick_check(force) 가 성공해야
	// 백업이 돈다. 실패는 모달로 알리되 프로세스는 계속 산다.
	std::string sError;
	if (m_pState->QuickCheck->RunIfDue(true) == pynote::core::storage::E_QUICK_CHECK_RESULT::Failed)
	{
		sError = m_pState->QuickCheck->LastError();
		if (sError.empty()) { sError = "quick_check failed"; }
	}
	else
	{
		bool bCreated = false;
		std::string sDestination;
		if (m_pState->BackupManager->RunIfDue(false, &bCreated, &sDestination) !=
			pynote::core::storage::E_BACKUP_RESULT::Ok)
		{
			sError = m_pState->BackupManager->LastError();
			if (sError.empty()) { sError = "automatic backup failed"; }
		}
	}
	if (sError.empty()) { return(true); }
	m_pState->report_maintenance_failure(sError);
	return(false);
}

bool CApplication::RebindWindowDocument(
	pynote::core::application::WINDOW_TOKEN _Token, const std::optional<std::string>& _sDocumentId)
{
	return(m_pState->Registry.RebindDocument(_Token, _sDocumentId));
}

bool CApplication::PersistWindowState(
	pynote::core::application::WINDOW_TOKEN _Token,
	const std::string& _sWorkspaceId, const std::optional<std::string>& _sDocumentId)
{
	if (!m_pState->Registry.Contains(_Token) || !m_pState->Repositories) { return(false); }
	// 문서가 없는 창(페이지를 세우지 못한 창)은 빈 행을 남긴다 - 거절하면 그 창은 닫히지도 않는다.
	std::vector<std::string> DocumentIds;
	if (_sDocumentId) { DocumentIds.push_back(*_sDocumentId); }
	pynote::core::domain::S_WORKSPACE_WINDOW Saved;
	if (m_pState->Repositories->SaveWorkspaceWindow(
		_sWorkspaceId, DocumentIds, _sDocumentId, &Saved) !=
		pynote::core::storage::E_REPO_RESULT::Ok)
	{
		return(false);
	}
	return(true);
}

bool CApplication::LoadDocumentSplit(
	const std::string& _sWorkspaceId, const std::string& _sDocumentId,
	std::optional<std::pair<int, int>>* _pSplitSizesDip)
{
	if (!_pSplitSizesDip || !m_pState->Repositories) { return(false); }
	pynote::core::application::C_WORKSPACE_STATE_STORE Store(
		m_pState->Database, *m_pState->Repositories, _sWorkspaceId);
	pynote::core::application::S_DOCUMENT_UI_STATE State;
	if (Store.LoadDocumentUiState(_sDocumentId, &State) != pynote::core::storage::E_REPO_RESULT::Ok)
	{
		return(false);
	}
	_pSplitSizesDip->reset();
	if (State.EditorSplitSizes)
	{
		const std::int64_t nLeft = State.EditorSplitSizes->first;
		const std::int64_t nRight = State.EditorSplitSizes->second;
		if (nLeft <= 0 || nRight <= 0 ||
			nLeft > static_cast<std::int64_t>((std::numeric_limits<int>::max)()) ||
			nRight > static_cast<std::int64_t>((std::numeric_limits<int>::max)()))
		{
			return(false);
		}
		*_pSplitSizesDip = std::pair<int, int>{
			static_cast<int>(nLeft), static_cast<int>(nRight) };
	}
	return(true);
}

pynote::platform::C_WIN32_DEVICE_SETTINGS& CApplication::Settings() { return(m_pState->Settings); }
pynote::core::storage::C_DATABASE& CApplication::Database() { return(m_pState->Database); }
pynote::core::storage::C_REPOSITORIES& CApplication::Repositories() { return(*m_pState->Repositories); }
pynote::core::application::C_CARD_SERVICE& CApplication::CardService() { return(*m_pState->CardService); }
pynote::core::application::C_DRAFT_COORDINATOR& CApplication::DraftCoordinator()
{
	return(*m_pState->DraftCoordinator);
}
pynote::core::application::C_SAVE_COORDINATOR& CApplication::SaveCoordinator()
{
	return(*m_pState->SaveCoordinator);
}
HACCEL CApplication::Accelerator() const noexcept { return(m_pState->hAccelerator); }
void CApplication::ShowSearchDialog(HWND _hOwner)
{
	if (!m_pState->SearchDialog.Hwnd()) { m_pState->SearchDialog.Initialize(m_pState->hInstance); }
	// 원본의 검색 창은 창마다 있다. 여기는 하나를 나눠 쓰므로 띄운 창을 요청 창으로 다시 묶는다.
	pynote::core::application::WINDOW_TOKEN Requesting = 0;
	for (const auto& Entry : m_pState->Windows)
	{
		if (Entry.second && Entry.second->m_hWnd == _hOwner) { Requesting = Entry.first; }
	}
	pynote::shell::S_SEARCH_DIALOG_PORTS Ports;
	Ports.Planner = std::make_shared<const pynote::core::application::C_SEARCH_RESULT_PLANNER>(
		*m_pState->Repositories);
	Ports.ReportError = [](const std::string& _sMessage)
	{
		DBGPRINT(L"검색 오류: %s", wide(_sMessage).c_str());
	};
	Ports.Activate = [this, Requesting](const std::string& _sDocumentId, const std::optional<std::string>& _sCardId)
	{
		// 원본 open_search_result(app.py:622~643) - 소유 창을 앞으로 가져온 뒤 그 창의 페이지에서 카드를 연다.
		if (!this->OpenSearchResult(Requesting, _sDocumentId, std::nullopt) || !_sCardId) { return; }
		const auto it = m_pState->DocumentWindows.find(_sDocumentId);
		C_MAIN* pOwnerWindow = it == m_pState->DocumentWindows.end()
			? nullptr : m_pState->find_window(it->second);
		if (!pOwnerWindow || pOwnerWindow->DocumentPage().OpenCard(*_sCardId)) { return; }
		// 원본 page.open_card 는 삭제 카드만 알린다 - 없는 카드는 조용하다.
		pynote::core::domain::S_CARD Card;
		if (m_pState->Repositories->GetCard(*_sCardId, &Card) == pynote::core::storage::E_REPO_RESULT::Ok &&
			Card.sDocumentId == _sDocumentId && Card.nDeletedAtUs && m_pState->Services.ShowMessage)
		{
			m_pState->Services.ShowMessage(pOwnerWindow->m_hWnd, L"카드 열기 실패",
				L"'활성 카드가 아닙니다: " + wide(*_sCardId) + L"'", MB_ICONERROR);
		}
	};
	m_pState->SearchDialog.SetPorts(std::move(Ports));
	m_pState->SearchDialog.Show(_hOwner);
}

bool CApplication::InitializeDocumentList(
	pynote::core::application::WINDOW_TOKEN _Requesting, C_DOCUMENT_LIST_DIALOG& _Dialog)
{
	C_MAIN* pWindow = m_pState->find_window(_Requesting);
	if (!pWindow || !m_pState->Repositories) { return(false); }
	if (!m_pState->DocumentService)
	{
		m_pState->DocumentService = std::make_unique<pynote::core::application::C_DOCUMENT_SERVICE>(
			m_pState->Database, *m_pState->Repositories, []() { return(now_us()); },
			[State = m_pState.get()]() { return(State->make_identity("document")); });
	}
	pynote::shell::S_DOCUMENT_NAVIGATOR_CONTEXT Context;
	Context.pDatabase = &m_pState->Database;
	Context.pRepositories = m_pState->Repositories.get();
	Context.pService = m_pState->DocumentService.get();
	Context.pDevice = &m_pState->D2DDevice;
	Context.pText = &m_pState->TextEngine;
	Context.Prompts = m_pState->Services.DocumentPrompts;
	Context.DestructivePreflight = [this](const std::string& _sId) { return(this->DestructivePreflight(_sId)); };
	Context.Log = [](const std::wstring& _sMessage) { DBGPRINT(L"%s", _sMessage.c_str()); };

	C_DOCUMENT_LIST_DIALOG* pDialog = &_Dialog;
	const HWND hOwner = pWindow->m_hWnd;
	pynote::shell::S_DOCUMENT_LIST_EVENTS Events;
	// 원본 _open_document_from_list·_handle_document_created - 열렸을 때만 목록을 닫는다.
	Events.DocumentOpenRequested = [this, _Requesting, pDialog](const std::string& _sId)
	{
		if (this->OpenDocument(_Requesting, _sId)) { pDialog->Hide(); }
	};
	Events.OpenInNewWindowRequested = [this, pDialog](const std::string& _sId)
	{
		if (this->OpenDocumentInNewWindow(_sId)) { pDialog->Hide(); }
	};
	Events.DocumentCreated = [this, pDialog](const std::string& _sId)
	{
		if (this->OpenDocumentInNewWindow(_sId)) { pDialog->Hide(); }
		this->PublishDocumentChange(_sId);
	};
	Events.DocumentStateChanged = [this](const std::string& _sId) { this->PublishDocumentChange(_sId); };
	// 원본 _purge_document(main_window.py:1395~) - 확인 절차와 삭제는 RunDocumentPurge 다.
	Events.DocumentPurgeRequested = [this, hOwner](const std::string& _sId)
	{
		pynote::core::application::C_PURGE_SERVICE PurgeService(
			m_pState->Database, *m_pState->Repositories, []() { return(now_us()); });
		pynote::shell::S_DOCUMENT_PURGE_CONTEXT Purge;
		Purge.pDatabase = &m_pState->Database;
		Purge.pService = &PurgeService;
		Purge.Prompts = m_pState->Services.DocumentPrompts;
		Purge.DestructivePreflight = [this](const std::string& _sDocumentId)
		{
			return(this->DestructivePreflight(_sDocumentId));
		};
		// 원본은 삭제 직전에 정책을 다시 읽는다(policy_store.load()).
		Purge.RetentionDays = [this]() -> std::optional<std::int64_t>
		{
			const auto Policy = pynote::shell::LoadDataPolicy(m_pState->Database);
			if (!Policy) { return(std::nullopt); }
			return(Policy->nTrashRetentionDays);
		};
		Purge.Purged = [this](const std::string& _sDocumentId) { this->PublishDocumentChange(_sDocumentId); };
		Purge.Log = [](const std::wstring& _sMessage) { DBGPRINT(L"%s", _sMessage.c_str()); };
		static_cast<void>(pynote::shell::RunDocumentPurge(hOwner, _sId, Purge));
	};
	return(_Dialog.Initialize(m_pState->hInstance, hOwner, Context, Events));
}
C_SEARCH_DIALOG& CApplication::SearchDialog() { return(m_pState->SearchDialog); }
d2d::C_D2D_DEVICE& CApplication::D2DDevice() { return(m_pState->D2DDevice); }
d2d::C_D2D_BRUSH_CACHE& CApplication::BrushCache() { return(m_pState->BrushCache); }
d2d::C_D2D_TEXT& CApplication::TextEngine() { return(m_pState->TextEngine); }
