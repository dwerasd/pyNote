#pragma once

#include <windows.h>

// windows.h 의 CreateEvent 매크로가 살아 있는 채로 아래 core 헤더를 읽는다 - 여기서 걷으면
// ATL/WTL 템플릿(atlbase.h:5360·atlapp.h:1068)의 ::CreateEvent 호출이 인스턴스화 시점에
// 식별자를 잃는다(실측 C3861/C2039). 매크로가 repositories.h 의 CreateEvent 멤버 이름을
// 바꾸지만 이 헤더를 읽는 TU 중 그 멤버를 부르는 것은 없다(종전 CApplication.cpp 와 같다).
#include "CChangeBus.h"
#include "CDocumentNavigator.h"
#include "CDocumentPage.h"
#include "CImportDialog.h"
#include "pynote/core/application/card_service.h"
#include "pynote/core/application/file_binding_service.h"
#include "pynote/core/application/import_pipeline.h"
#include "pynote/core/application/window_lifecycle.h"
#include "pynote/core/domain/models.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/platform/win32_file_binding_support.h"
#include "pynote/platform/win32_import_support.h"
#include "pynote/platform/win32_single_instance.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace d2d
{
	class C_D2D_BRUSH_CACHE;
	class C_D2D_DEVICE;
	class C_D2D_TEXT;
}

namespace pynote::platform
{
	class C_WIN32_DEVICE_SETTINGS;
}

namespace pynote::core::application
{
	class C_CARD_SERVICE;
	class C_DRAFT_COORDINATOR;
	class C_SAVE_COORDINATOR;
}
namespace pynote::core::storage { class C_DATABASE; class C_REPOSITORIES; }

class C_DOCUMENT_LIST_DIALOG;
class C_MAIN;
class C_SEARCH_DIALOG;
class C_SETTINGS_DIALOG;

// 파일 대화상자 한 번의 요청이다(원본 QFileDialog.getSaveFileName · getOpenFileName).
struct S_FILE_PICK
{
	bool bSave{ true };
	std::wstring sTitle;
	// 미리 채울 파일 이름이나 전체 경로. 비면 빈 칸이다.
	std::wstring sInitialPath;
	// {이름, 패턴} 쌍. 첫 항목이 기본 선택이다.
	std::vector<std::pair<std::wstring, std::wstring>> Filters;
};

struct S_PICKED_FILE
{
	std::wstring sPath;
	std::size_t nFilter{ 0 };
};

std::optional<S_PICKED_FILE> PickFileWithSystemDialog(HWND _hOwner, const S_FILE_PICK& _Request);
// 원본 QInputDialog.getItem("줄바꿈 형식"). 값은 CRLF 를 골랐는지이고 취소면 비어 있다.
std::optional<bool> PickNewlineWithDialog(HWND _hOwner);

// 앱 객체가 프로세스 밖(모달 대화상자·전경 창·레지스트리)에 닿는 자리를 한곳에 모은 주입
// 지점이다. 제품은 ProductionServices() 를 쓰고 시험은 자기 값을 만들어 준다. 비어 있는
// 함수는 아무 일도 하지 않는다 - 시험이 하나를 빠뜨려도 진짜 대화상자가 열리지 않는다.
struct S_APPLICATION_SERVICES
{
	// 장치 설정이 한 번 이관해 오는 레지스트리 뿌리(HKCU 아래). 비면 초기화가 실패한다.
	std::wstring sSettingsRegistryRoot;
	int nShowCommand{ SW_SHOWNORMAL };
	// 안내 한 장. 마지막 인자는 MB_ICONINFORMATION · MB_ICONWARNING · MB_ICONERROR 다.
	std::function<void(HWND _hParent, const std::wstring& _sTitle, const std::wstring& _sText,
		UINT _nIcon)> ShowMessage;
	std::function<void(HWND _hWindow)> BringToFront;
	// 자동 저장이 실패한 뒤에만 묻는다. 비면 편집을 계속한다.
	C_DOCUMENT_PAGE::LeavePrompt AskLeave;
	// 이 항목만 예외다 - 비면 페이지의 기본 대화상자가 열리므로 시험은 반드시 채운다.
	C_DOCUMENT_PAGE::DragDeletePrompt AskDragDelete;
	// 이력 화면의 복구 확인 상자와 복구 실패 알림. 비면 복구 단추는 아무것도 하지 않는다.
	C_DOCUMENT_PAGE::HistoryRestoreConfirm AskHistoryRestore;
	C_DOCUMENT_PAGE::HistoryFailureNotice ShowHistoryFailure;
	std::function<UINT(HMENU, POINT)> TrackContextMenu;
	std::function<HRESULT(IDataObject*, IDropSource*, DWORD, DWORD*)> RunDrag;
	std::function<void(HWND _hParent)> ShowAbout;
	// 문서 목록의 제목 입력·확인·안내다. 항목이 비면 취소(아니요)로 본다.
	pynote::shell::S_DOCUMENT_PROMPTS DocumentPrompts;
	// 설정 창을 모달로 돌린다. 비면 설정 명령은 아무 일도 하지 않는다.
	std::function<void(C_SETTINGS_DIALOG&, HINSTANCE, HWND)> RunSettingsDialog;
	// 설정 창의 백업 폴더 선택기다. 비면 찾아보기는 아무 일도 하지 않는다.
	std::function<std::optional<std::wstring>(HWND, const std::wstring&)> PickFolder;
	// 초안 나이(원본 time.monotonic_ns)와 쓰기 지연(perf_counter_ns)을 재는 단조 시계다.
	// 비면 steady_clock 이다. 시험은 자기 시계를 넣어 나이 압력을 만든다.
	std::function<std::int64_t()> DraftAgeClockUs;
	std::function<std::int64_t()> DraftPerformanceClockNs;
	// 가져오기 대화 상자의 "파일 선택" 이다(원본 QFileDialog.getOpenFileName). 비면 고른 파일이
	// 없는 것으로 본다.
	std::function<std::optional<std::wstring>(HWND _hOwner)> PickImportFile;
	// 남은 recovery draft 의 처분(복구/버리기/나중에)을 묻는다. 비면 묻지 않고 초안을 그대로 둔다.
	C_DOCUMENT_PAGE::RecoveryPrompt AskRecovery;
	// 파일 메뉴의 내보내기·백업·복원이 쓰는 대화상자다. 비면 아무것도 하지 않는다.
	std::function<std::optional<S_PICKED_FILE>(HWND _hParent, const S_FILE_PICK& _Request)> PickFile;
	std::function<std::optional<bool>(HWND _hParent)> PickExportNewline;
	// 파일 열기 상자(원본 main_window.py _open_file). 취소는 nullopt 다.
	std::function<std::optional<std::wstring>(HWND _hParent)> PickOpenPath;
	// 결속 화면의 상자들. ReportError 는 창이 ShowMessage 로 채운다.
	C_DOCUMENT_PAGE::S_FILE_PROMPTS FilePrompts;
};

S_APPLICATION_SERVICES ProductionServices();

// 원본 _ask_recovery_choice(app.py:1070, card_editor.py:1353) 의 상자 본문이다. 결선 상자가 쓰며
// 창 없이 시험한다.
std::wstring ComposeRecoveryQuestion(
	const pynote::core::application::S_DRAFT_RECOVERY_CANDIDATE& _Candidate,
	C_DOCUMENT_PAGE::E_RECOVERY_CONTEXT _eContext);

// 기동 인자·두 번째 실행이 넘긴 경로를 여는 판정이다 - 원본 WindowManager.open_path
// (app.py:660~684) + MainWindow.open_file_path(ui/main_window.py:1230~1253) +
// DocumentPage.open_file(ui/document_page.py:315~360) 중 포팅 가능한 부분.
//
// 판정을 헤더에 두면 창 없이 시험할 수 있다. 저장소·카드 서비스·문단 파서·결속 파일
// 시스템은 시험도 실물을 쓰고 대역은 창과 대화상자뿐이다.
struct S_OPEN_PATH_SHELL
{
	// 원본 _report_path_open_failure(app.py:702~711)·_error_reporter 자리. 결선 기본값은 MessageBoxW 다.
	std::function<void(const std::wstring& _sTitle, const std::wstring& _sText)> ShowDialog;
	// 결속 적중 갈래 - 소유 창(없으면 요청 창)에 문서를 열고 카드를 표시·활성화한다.
	std::function<bool(const std::string& _sCardId)> RouteBoundCard;
	// 새 결속 갈래 - 창을 만들고 그 창이 연 문서 id 를 돌려준다(원본 create_window).
	// 이름에 CreateWindow 를 쓰지 않는다 - windows.h 의 매크로가 CreateWindowW 로 바꾼다.
	std::function<bool(std::string* _psDocumentId)> CreateWindowForFile;
	// 방금 만든 창에서 카드를 표시하고 그 창을 활성화한다.
	std::function<bool(const std::string& _sCardId)> RevealAndActivate;
	// 원본 _now_us. bound_at_us 와 synced_at_us 는 같은 시각이다(document_page.py:874~891).
	std::function<std::int64_t()> Now;
};

inline bool ResolveOpenPath(
	const std::wstring& _sPath,
	pynote::core::storage::C_REPOSITORIES& _Repositories,
	pynote::core::application::C_CARD_SERVICE& _CardService,
	const pynote::core::domain::C_PARAGRAPH_PARSER& _Parser,
	pynote::core::application::I_BINDING_FILE_SYSTEM& _FileSystem,
	const S_OPEN_PATH_SHELL& _Shell)
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;

	const std::wstring sFileName = std::filesystem::path(_sPath).filename().native();
	std::string sUtf8Path;
	{
		if (_sPath.empty()) { return(false); }
		const int nRequired = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
			_sPath.data(), static_cast<int>(_sPath.size()), nullptr, 0, nullptr, nullptr);
		if (nRequired <= 0) { return(false); }
		sUtf8Path.assign(static_cast<std::size_t>(nRequired), '\0');
		if (::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, _sPath.data(),
			static_cast<int>(_sPath.size()), sUtf8Path.data(), nRequired, nullptr, nullptr) != nRequired)
		{
			return(false);
		}
	}
	std::string sResolved;
	std::string sPathKey;
	if (!pynote::platform::ResolveBindingPath(sUtf8Path, &sResolved, &sPathKey)) { return(false); }

	// 1) 결속 적중 - 그 카드를 이미 연 창으로 라우팅한다(원본 app.py:663~672).
	domain::S_FILE_BINDING Existing;
	const auto eExisting = _Repositories.FindActiveBindingByPath(sPathKey, &Existing);
	if (eExisting == storage::E_REPO_RESULT::Ok) { return(_Shell.RouteBoundCard(Existing.sCardId)); }
	if (eExisting != storage::E_REPO_RESULT::NotFound) { return(false); }

	// 2) 부재 경로·디렉터리 - 알리고 창을 만들지 않는다(원본 app.py:667~669·702~711).
	std::error_code FileError;
	if (!std::filesystem::is_regular_file(_sPath, FileError))
	{
		std::error_code DirectoryError;
		const bool bDirectory = std::filesystem::is_directory(_sPath, DirectoryError);
		_Shell.ShowDialog(L"파일 열기", sFileName +
			(bDirectory ? L": 디렉터리는 열 수 없습니다." : L": 파일을 찾을 수 없습니다."));
		return(false);
	}

	// 3) 새 파일. 상한 + 1 로 읽어야 4 MiB 초과를 절단이 아니라 초과로 판정한다
	// (원본 document_page.py:322~333, import_pipeline.cpp:136~137 과 같은 관례).
	std::vector<std::uint8_t> Bytes;
	std::string sReadError;
	if (!pynote::platform::ReadFileBounded(
		sResolved, app::MAX_IMPORT_FILE_BYTES + 1, &Bytes, &sReadError))
	{
		std::wstring sWideError;
		{
			const int nRequired = sReadError.empty() ? 0 : ::MultiByteToWideChar(
				CP_UTF8, 0, sReadError.data(), static_cast<int>(sReadError.size()), nullptr, 0);
			if (nRequired > 0)
			{
				sWideError.assign(static_cast<std::size_t>(nRequired), L'\0');
				::MultiByteToWideChar(CP_UTF8, 0, sReadError.data(),
					static_cast<int>(sReadError.size()), sWideError.data(), nRequired);
			}
		}
		_Shell.ShowDialog(L"파일 열기 실패", sFileName + L": " + sWideError);
		return(false);
	}
	if (Bytes.size() > app::MAX_IMPORT_FILE_BYTES)
	{
		_Shell.ShowDialog(L"파일 열기 실패", sFileName + L": 파일당 4 MiB 상한을 초과했습니다.");
		return(false);
	}

	app::S_DETECTED_TEXT Detected;
	if (!app::DetectText(Bytes, app::StrictLegacyDecoder(
		pynote::platform::DecodeSystemAnsiStrict), &Detected))
	{
		// 원본의 "사본 가져오기" 선택지(document_page.py:802~814)는 가져오기 UI 가 W7 이라
		// 안내만 남긴다 - 부분 이식이다.
		// 문구는 원본 document_page.py:807 그대로(파일명 접두) - 설계지시서 인용의 축약형이 아니다.
		_Shell.ShowDialog(L"결속할 수 없는 파일",
			sFileName + L" 파일은 텍스트로 해석되지 않아 편집 결과를 되쓸 수 없습니다.");
		return(false);
	}

	// 점유 판정을 카드 생성보다 먼저 한다 - 휴지통 카드의 결속 행 삭제라는 부작용이 있어
	// 순서가 관측된다(원본 document_page.py:341~342).
	app::S_BINDING_PATH_RESOLUTION Resolution;
	if (!app::PrepareBindingPath(_Repositories, sPathKey, &Resolution)) { return(false); }
	if (Resolution.eStatus == app::E_BINDING_PATH_STATUS::HeldByActiveCard)
	{
		_Shell.ShowDialog(L"파일 열기 실패", sFileName + L": 이미 다른 카드에 결속된 파일입니다.");
		return(false);
	}

	if (_Parser.IsZeroParagraphInput(Detected.sText))
	{
		// CEILING: 문단 0 파일은 W6 까지 열리지 않는다 - 결속 대기 상태를 들고 있을 편집
		// 세션이 포팅본에 없다.
		_Shell.ShowDialog(L"파일 열기", L"빈 파일 결속은 편집기 이식 뒤 지원됩니다");
		return(false);
	}

	std::string sDocumentId;
	if (!_Shell.CreateWindowForFile(&sDocumentId) || sDocumentId.empty()) { return(false); }
	std::vector<domain::S_CARD> Created;
	if (_CardService.CreateCards(sDocumentId, Detected.sText,
		domain::E_CAPTURE_OPERATION_SOURCE::Import, false, std::nullopt, &Created) !=
		app::E_CARD_SERVICE_RESULT::Ok)
	{
		_Shell.ShowDialog(L"파일 열기 실패", sFileName + L": 카드를 만들지 못했습니다.");
		return(false);
	}
	if (Created.size() != 1)
	{
		_Shell.ShowDialog(L"파일 열기 실패", sFileName + L": 카드가 정확히 한 장 생성되지 않았습니다.");
		return(false);
	}

	// 원본 _binding_for_opened_file(document_page.py:865~892) 그대로다 - synced_size 는 stat 의
	// 크기가 아니라 방금 읽은 바이트 길이이고, mtime 은 stat 실패 시 값 없음이다.
	const std::int64_t nNowUs = _Shell.Now();
	domain::S_FILE_BINDING Binding;
	Binding.sCardId = Created.front().sId;
	Binding.sPath = sResolved;
	Binding.sPathKey = sPathKey;
	Binding.sEncoding = Detected.sEncoding;
	Binding.bBom = Detected.bBom;
	Binding.eNewline = Detected.eNewline;
	Binding.bTrailingNewline = Detected.bTrailingNewline;
	Binding.nBoundAtUs = nNowUs;
	Binding.nSyncedSize = static_cast<std::int64_t>(Bytes.size());
	std::int64_t nStatSize = 0;
	std::int64_t nStatMtimeNs = 0;
	if (_FileSystem.Stat(sResolved, &nStatSize, &nStatMtimeNs)) { Binding.nSyncedMtimeNs = nStatMtimeNs; }
	Binding.sSyncedHash = app::HashBytes(Bytes);
	Binding.nSyncedAtUs = nNowUs;
	if (_Repositories.UpsertFileBinding(Binding) != storage::E_REPO_RESULT::Ok) { return(false); }
	return(_Shell.RevealAndActivate(Binding.sCardId));
}

class CApplication
{
public:
	enum class E_INITIALIZE_RESULT
	{
		Primary,
		SecondaryNotified,
		Failure,
	};

	explicit CApplication(S_APPLICATION_SERVICES _Services = ProductionServices());
	~CApplication();

	CApplication(const CApplication&) = delete;
	CApplication& operator=(const CApplication&) = delete;

	E_INITIALIZE_RESULT Initialize(
		HINSTANCE _hInstance, const pynote::platform::S_WIN32_STARTUP_OPTIONS& _Options);
	int Run();
	void Shutdown();

	const S_APPLICATION_SERVICES& Services() const noexcept;
	// 창의 페이지가 함께 보는 기동 복구 상태. 질문 함수가 없는 구성이면 nullptr 다.
	C_DOCUMENT_PAGE::S_RECOVERY_STATE* RecoveryState() noexcept;
	// 원본 WindowManager.windows - 살아 있는 창을 생성 순서대로 돌려준다.
	std::vector<C_MAIN*> Windows() const;
	bool MaintenanceTimerActive() const noexcept;
	const std::wstring& DatabasePath() const noexcept;

	// 원본 create_window(app.py:556~577). 지정 문서를 열 수 없으면 기본 채움으로 되돌린다.
	bool CreateMainWindow(const std::optional<std::string>& _sInitialDocumentId = std::nullopt);
	// 원본 _create_new_document(main_window.py:749~756) - 새 문서를 만들어 새 창에 연다.
	bool CreateDocumentInNewWindow();
	void RequestCloseWindow(pynote::core::application::WINDOW_TOKEN _Token);
	void RequestApplicationQuit();
	// WM_ENDSESSION(참) 의 자리다. 원본 aboutToQuit -> prepare_shutdown(app.py:837~842) - 묻지 않고
	// 전 창의 작업 공간 행과 geometry 를 적으며 복원 행을 지우지 않는다. 한 번만 돈다.
	void EndSession();
	// 대기 중인 초안 유휴 타이머 id 다(디스패처의 WM_TIMER). 시험이 만료를 직접 보낸다.
	std::vector<UINT_PTR> PendingDraftTimers() const;
	void NotifyWindowActivated(pynote::core::application::WINDOW_TOKEN _Token);
	void NotifyWindowNcDestroy(pynote::core::application::WINDOW_TOKEN _Token);

	// 앱이 버스를 하나 소유한다(CAP-PL-012). 창은 파괴 전에 구독을 해제한다.
	pynote::shell::C_DOCUMENT_CHANGE_BUS& ChangeBus();
	// 원본 publish_document_change(app.py:672~675) 의 2 단이다 - 발행 뒤 문서 -> 창
	// 소유 매핑을 다시 계산하고, 한 문서가 두 창에 열렸으면 false 다.
	bool PublishDocumentChange(const std::string& _sDocumentId);
	// 원본 open_document(app.py:579~594) - 다른 창이 연 문서면 그 창을 활성화하고 아니면
	// 요청 창에서 제자리로 바꿔 연다.
	bool OpenDocument(
		pynote::core::application::WINDOW_TOKEN _Requesting, const std::string& _sDocumentId);
	// 원본 open_document_in_new_window(app.py:596~620).
	bool OpenDocumentInNewWindow(const std::string& _sDocumentId);
	// 원본 open_search_result(app.py:622~643) - 문서를 소유한 창에서 카드까지 연다.
	bool OpenSearchResult(
		pynote::core::application::WINDOW_TOKEN _Requesting, const std::string& _sDocumentId,
		const std::optional<std::string>& _sCardId);
	// 원본 open_path(app.py:645~672).
	bool OpenPath(const std::wstring& _sPath);
	// 원본 MainWindow._open_import_dialog(main_window.py) - 요청 창의 "파일 가져오기" 메뉴다.
	void ShowImportDialog(pynote::core::application::WINDOW_TOKEN _Requesting);
	// 원본 WindowManager.import_controller(app.py). 초기화 전에는 nullptr 다.
	pynote::core::application::C_IMPORT_CONTROLLER* ImportController() const noexcept;
	// 원본 destructive_preflight(app.py:749~755) - 문서를 바꾸거나 지우기 전에 그 문서를 연
	// 창의 편집기가 이탈을 승인하는지 묻는다. 연 창이 없으면 승인이다.
	bool DestructivePreflight(const std::string& _sDocumentId);
	std::optional<std::string> DocumentTitle(const std::string& _sDocumentId);
	// 외부 소멸로 비워진 창을 다시 채울 문서를 고른다(없으면 새로 만든다).
	std::optional<std::string> ChooseRefillDocument(
		pynote::core::application::WINDOW_TOKEN _Token);
	void StartAutomaticMaintenance();
	bool RunAutomaticMaintenance();

	// 창이 다른 문서로 바뀌었음을 소유 등록에 반영한다. 다른 창이 이미 소유했으면 거짓이다.
	bool RebindWindowDocument(
		pynote::core::application::WINDOW_TOKEN _Token,
		const std::optional<std::string>& _sDocumentId);
	bool PersistWindowState(
		pynote::core::application::WINDOW_TOKEN _Token,
		const std::string& _sWorkspaceId, const std::optional<std::string>& _sDocumentId);
	bool LoadDocumentSplit(
		const std::string& _sWorkspaceId, const std::string& _sDocumentId,
		std::optional<std::pair<int, int>>* _pSplitSizesDip);

	pynote::platform::C_WIN32_DEVICE_SETTINGS& Settings();
	pynote::core::storage::C_DATABASE& Database();
	pynote::core::storage::C_REPOSITORIES& Repositories();
	pynote::core::application::C_CARD_SERVICE& CardService();
	pynote::core::application::C_DRAFT_COORDINATOR& DraftCoordinator();
	pynote::core::application::C_SAVE_COORDINATOR& SaveCoordinator();
	HACCEL Accelerator() const noexcept;
	void ShowSearchDialog(HWND _hOwner);
	C_SEARCH_DIALOG& SearchDialog();
	// 원본 _open_document_list 의 생성 절반이다 - 요청 창 소유의 목록 창을 만들고 신호를 잇는다.
	bool InitializeDocumentList(
		pynote::core::application::WINDOW_TOKEN _Requesting, C_DOCUMENT_LIST_DIALOG& _Dialog);
	d2d::C_D2D_DEVICE& D2DDevice();
	d2d::C_D2D_BRUSH_CACHE& BrushCache();
	d2d::C_D2D_TEXT& TextEngine();

private:
	struct S_STATE;
	std::unique_ptr<S_STATE> m_pState;
};
