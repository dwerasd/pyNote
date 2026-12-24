#include "CDocumentPage.h"

// ATL/WTL 은 CreateEvent 매크로가 살아 있을 때 읽어야 한다 - 아래 #undef 뒤에 두면
// atlbase.h·atlapp.h 의 ::CreateEvent 호출이 식별자를 잃는다(실측 C3861/C2039).
#include "CCardList.h"
#include "CTextEditor.h"
#include "CFindBar.h"

#ifdef CreateEvent
#undef CreateEvent
#endif

#include "Resource.h"
#include "CHistoryView.h"
#include "CCardTrashDialog.h"
#include "CThreadModalGuard.h"
#include "CMessageBoxLabels.h"
#include "pynote/core/application/card_service.h"
#include "pynote/core/application/purge_service.h"
#include "pynote/core/application/draft_coordinator.h"
#include "pynote/core/application/file_binding_service.h"
#include "pynote/core/application/first_input_capture.h"
#include "pynote/core/application/save_coordinator.h"
#include "pynote/core/application/workspace_state.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"

// 파일 드롭(W5 S5) - core 가져오기 실행기와 파일 판독.
#include "pynote/core/application/drop_import_plan.h"
#include "pynote/core/application/import_controller.h"
#include "pynote/core/application/import_pipeline.h"
#include "pynote/platform/win32_file_binding_support.h"
#include "pynote/platform/win32_import_support.h"
#include <filesystem>

#include "CChangeBus.h"
#include "CDocumentListShell.h"

#include <CommCtrl.h>
#include <DarkCore/DPrint.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#pragma comment(lib, "Comctl32")

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;

	std::wstring wide(const std::string& _sValue)
	{
		if (_sValue.empty()) { return(std::wstring{}); }
		const int nSize = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
			_sValue.data(), static_cast<int>(_sValue.size()), nullptr, 0);
		if (nSize <= 0) { return(std::wstring{}); }
		std::wstring Result(static_cast<std::size_t>(nSize), L'\0');
		return(::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, _sValue.data(),
			static_cast<int>(_sValue.size()), Result.data(), nSize) == nSize ? Result : std::wstring{});
	}

	std::string utf8(std::wstring _sValue)
	{
		std::wstring Normalized;
		Normalized.reserve(_sValue.size());
		for (std::size_t nIndex = 0; nIndex < _sValue.size(); ++nIndex)
		{
			// P1 프로브 normalize_lf 와 같은 규칙으로 CR/CRLF 를 전부 LF 로 접는다.
			if (_sValue[nIndex] == L'\r')
			{
				if (nIndex + 1 < _sValue.size() && _sValue[nIndex + 1] == L'\n') { ++nIndex; }
				Normalized.push_back(L'\n');
			}
			else { Normalized.push_back(_sValue[nIndex]); }
		}
		if (Normalized.empty()) { return(std::string{}); }
		const int nSize = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
			Normalized.data(), static_cast<int>(Normalized.size()), nullptr, 0, nullptr, nullptr);
		if (nSize <= 0) { return(std::string{}); }
		std::string Result(static_cast<std::size_t>(nSize), '\0');
		return(::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, Normalized.data(),
			static_cast<int>(Normalized.size()), Result.data(), nSize, nullptr, nullptr) == nSize ?
			Result : std::string{});
	}

	std::int64_t now_us()
	{
		return(std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::system_clock::now().time_since_epoch()).count());
	}

	// 파일 오류 문구는 UTF-8 이 아닐 수 있다(core·platform 의 좁은 리터럴은 CP949).
	std::wstring error_text(const std::string& _sValue)
	{
		std::wstring sText = wide(_sValue);
		if (!sText.empty() || _sValue.empty()) { return(sText); }
		const int nSize = ::MultiByteToWideChar(949, 0, _sValue.data(), static_cast<int>(_sValue.size()), nullptr, 0);
		sText.resize(static_cast<std::size_t>((std::max)(0, nSize)));
		::MultiByteToWideChar(949, 0, _sValue.data(), static_cast<int>(_sValue.size()), sText.data(), nSize);
		return(sText);
	}

	std::wstring file_name_of(const std::string& _sPath)
	{
		return(std::filesystem::path(wide(_sPath)).filename().native());
	}

	// 원본 휴지통 항목 "기록 #{capture_seq} · {body[:120]}" 이다. 120 은 코드 포인트 수다.
	// CEILING: 원본은 줄바꿈을 그대로 여러 줄로 보인다. 표준 목록 상자는 한 줄이라 공백으로 바꾼다 -
	// 필요하면 오너 드로우 목록으로 올린다.
	std::wstring trash_item_text(const domain::S_CARD& _Card)
	{
		std::size_t nEnd = 0;
		for (std::size_t nPoints = 0; nEnd < _Card.sBody.size(); ++nEnd)
		{
			if ((static_cast<unsigned char>(_Card.sBody[nEnd]) & 0xC0) != 0x80 && ++nPoints > 120) { break; }
		}
		std::wstring sBody = wide(_Card.sBody.substr(0, nEnd));
		std::replace_if(sBody.begin(), sBody.end(),
			[](wchar_t _c) { return(_c == L'\r' || _c == L'\n' || _c == L'\t'); }, L' ');
		return(L"기록 #" + std::to_wstring(_Card.nCaptureSeq) + L" · " + sBody);
	}

	// 부록 A-1 순서 그대로다(index = enum order) - S5 정렬 콤보의 유일한 사실 출처.
	int sort_combo_index(domain::E_CARD_LIST_SORT_MODE _eMode) noexcept
	{
		switch (_eMode)
		{
		case domain::E_CARD_LIST_SORT_MODE::Position: return(1);
		case domain::E_CARD_LIST_SORT_MODE::Capture: return(2);
		default: return(0);
		}
	}

	// 부록 A-2 순서 그대로다(index 0 = 필터 없음) - S5 출처 필터 콤보의 유일한 사실 출처.
	std::optional<domain::E_CARD_SOURCE> source_filter_for_index(int _nIndex) noexcept
	{
		switch (_nIndex)
		{
		case 1: return(domain::E_CARD_SOURCE::Typing);
		case 2: return(domain::E_CARD_SOURCE::Paste);
		case 3: return(domain::E_CARD_SOURCE::Mixed);
		case 4: return(domain::E_CARD_SOURCE::Import);
		case 5: return(domain::E_CARD_SOURCE::Restore);
		default: return(std::nullopt);
		}
	}

	// ---- 파일 드롭(W5 S5) ----
	// 원본 path.exists()/is_dir()/is_file() 판정이다(심볼릭 링크는 따라간다).
	app::E_DROP_PATH_KIND inspect_drop_path(const app::S_DROP_IMPORT_CANDIDATE& _Candidate)
	{
		std::error_code Error;
		const auto Status = std::filesystem::status(std::filesystem::path(wide(_Candidate.sPath)), Error);
		if (!std::filesystem::exists(Status)) { return(app::E_DROP_PATH_KIND::Missing); }
		if (std::filesystem::is_directory(Status)) { return(app::E_DROP_PATH_KIND::Directory); }
		return(std::filesystem::is_regular_file(Status) ?
			app::E_DROP_PATH_KIND::LocalRegularFile : app::E_DROP_PATH_KIND::Other);
	}

	// 원본 Path 동등성(Windows) - 구분자를 통일하고 대소문자를 접는다.
	std::string drop_path_key(std::wstring _sPath)
	{
		std::replace(_sPath.begin(), _sPath.end(), L'/', L'\\');
		::CharLowerBuffW(_sPath.data(), static_cast<DWORD>(_sPath.size()));
		return(utf8(std::move(_sPath)));
	}

	// 편집면 아래 줄의 크기(96 DPI)다. 높이는 찾기 막대와 같다.
	constexpr int FOOTER_HEIGHT_DIP = 26;
	constexpr int FOOTER_SPACING_DIP = 6;
	constexpr int FOOTER_GAP_DIP = 2;
}

std::string NewUuid()
{
	GUID Id{};
	wchar_t Text[39]{};
	if (FAILED(::CoCreateGuid(&Id)) || !::StringFromGUID2(Id, Text, 39)) { return(std::string{}); }
	std::wstring sId(Text + 1, 36);
	::CharLowerBuffW(sId.data(), static_cast<DWORD>(sId.size()));
	return(utf8(std::move(sId)));
}

struct C_DOCUMENT_PAGE::S_STATE
{
	C_DOCUMENT_PAGE* pOwner{};
	HINSTANCE hInstance{};
	HWND hListHost{};
	HWND hEditorHost{};
	HWND hEditor{};
	HWND hFind{};
	HWND hReplace{};
	// 원본 DocumentPage 의 history_service 와 history 다. 화면은 두 pane 의 공통 부모 위에 얹는다.
	std::unique_ptr<app::C_HISTORY_SERVICE> HistoryService;
	C_HISTORY_VIEW History;
	// S5 정렬/출처 필터/휴지통 스트립과 카드 목록 소유 tooltips 창(spec §3.1.1/§3.2.8).
	HWND hSortCombo{};
	HWND hSourceFilter{};
	HWND hTrashButton{};
	HWND hTooltip{};
	storage::C_DATABASE* pDatabase{};
	storage::C_REPOSITORIES* pRepositories{};
	app::C_CARD_SERVICE* pCardService{};
	app::C_DRAFT_COORDINATOR* pDraftCoordinator{};
	app::C_SAVE_COORDINATOR* pSaveCoordinator{};
	std::unique_ptr<domain::C_CARD_LIST_PROJECTION> Projection;
	std::unique_ptr<app::C_FIRST_INPUT_CAPTURE> FirstInput;
	std::string sWorkspaceId;
	std::string sDocumentId;
	std::optional<std::string> sDraftId{};
	std::optional<std::string> sCurrentCardId{};
	// 원본 card_editor 의 _new_session: 카드 세션이 없는 편집면의 글을 받치는 NEW 초안이다.
	std::optional<std::string> sNewDraftId{};
	// 행 <-> 카드 매핑과 선택은 프로젝션이 단독 소유한다(구 ListCardIds 중복 소유 제거).
	C_CARD_LIST CardList;
	// hEditor 는 이 컨트롤의 창 핸들이다.
	C_TEXT_EDITOR Editor;
	// hFind·hReplace 는 이 막대의 입력이다. 편집면을 가리키므로 편집면 뒤에 둔다.
	C_FIND_BAR FindBar;
	C_DOCUMENT_PAGE::LeavePrompt LeavePrompt;
	C_DOCUMENT_PAGE::DragDeletePrompt DragDelete;
	C_DOCUMENT_PAGE::ChangeNotifier Notifier;
	C_DOCUMENT_PAGE::DropErrorReporter DropReporter;
	C_DOCUMENT_PAGE::S_CARD_TRASH_PROMPTS TrashPrompts;
	// 드롭 연결 중에는 열기 실패 상자를 띄우지 않는다.
	bool bQuietOpen{ false };
	// 상자가 도는 동안 페이지가 사라졌는지 보는 표식이다.
	std::shared_ptr<char> Alive{ std::make_shared<char>() };
	C_DOCUMENT_PAGE::RevealObserver Revealed;
	std::uint64_t nDropSequence{};
	// 기동 복구 상태(앱 소유). 원본 card_editor._recovery_dispositions 는 이 문서의 몫이며
	// 첫 진입에 한 번 쓴다. 마지막 open_card 가 "나중에" 로 물러났으면 복원 실패가 아니다.
	C_DOCUMENT_PAGE::S_RECOVERY_STATE* pRecovery{};
	std::map<std::string, app::E_DRAFT_DISPOSITION> RecoveryDispositions;
	bool bRecoveryDeclined{ false };
	C_DOCUMENT_PAGE::CleanupObserver CleanupObserved;
	// ---- 파일 결속 ----
	// 원본 _pending_binding: 문단이 0 개인 파일을 연 뒤 첫 카드가 생길 때까지 들고 있다.
	struct S_PENDING
	{
		app::S_PENDING_FILE_BINDING Binding;
		std::string sPathKey;
	};
	C_DOCUMENT_PAGE::S_FILE_PROMPTS FilePrompts;
	C_DOCUMENT_PAGE::FileStateNotifier FileStateChanged;
	std::optional<S_PENDING> Pending;
	// 원본 편집기 상태 문구 중 파일에 관한 것. 다음 편집·카드 전환·저장에서 지운다.
	std::wstring sFileStatus;
	pynote::platform::C_WIN32_BINDING_FILE_SYSTEM BindingFiles;
	// S5: 필터의 "현재 선택값" 은 core 가 아니라 페이지가 든다(선례 bMultiSelectionEnabled,
	// spec §3.1.7) - core 는 값을 소유할 getter 를 얻지 않는다. 비영속(canon §2-6/native §2-7):
	// S_DOCUMENT_UI_STATE 에 열이 없고 재오픈은 항상 "모든 출처" 로 보인다.
	std::optional<domain::E_CARD_SOURCE> eSourceFilter{};
	// 보기 메뉴로 켠 다중 선택. Init 이 프로젝션을 만든 직후 다시 건다(새 창도 영속값에서 시작).
	bool bMultiSelectionEnabled{ false };
	bool bSynchronizing{ false };
	bool bCleaned{ false };
	bool bCardSaveFailed{ false };
	// 원본 CardEditorWorkspace 의 status_label·cancel_button·save_button 이다.
	HWND hStatusLabel{};
	HWND hCancelButton{};
	HWND hSaveButton{};
	struct S_DRAFT_NOTICE
	{
		std::string sDraftId;
		std::wstring sText;
		bool bFailed{ false };
		bool operator==(const S_DRAFT_NOTICE&) const = default;
	};
	std::optional<S_DRAFT_NOTICE> DraftNotice{};
	// 마지막 저장이 확정한 시각(초안 id, 카드 updated_at). 더티가 되면 버린다.
	std::optional<std::pair<std::string, std::int64_t>> SavedAt{};
	// 그 저장이 함께 쓴 결속 파일의 이름이다. 없으면 비어 있다.
	std::wstring sSavedFile;
	// 상태 자리에 마지막으로 조립한 문안이다. 같으면 다시 쓰지 않아 안내가 남는다.
	std::wstring sShownStatus;

	// 원본 status_changed·session_changed 두 신호의 몫이다. _bForce 는 문안이 같아도 다시 쓴다.
	void refresh_footer_(bool _bForce = false)
	{
		if (!hStatusLabel) { return; }
		const bool bConnected = sDraftId && sCurrentCardId;
		if ((::IsWindowEnabled(hSaveButton) != FALSE) != bConnected)
		{
			// 포커스를 쥔 단추를 끄면 키 입력이 갈 곳이 없다 - 원본은 다음 컨트롤로 넘긴다.
			const HWND hFocus = ::GetFocus();
			if (!bConnected && (hFocus == hSaveButton || hFocus == hCancelButton)) { ::SetFocus(hEditor); }
			::EnableWindow(hCancelButton, bConnected);
			::EnableWindow(hSaveButton, bConnected);
		}
		// 결속 파일의 안내·쓰기 결과는 다음 편집이 걷을 때까지 저장 상태 자리에 남는다.
		std::wstring sText = sFileStatus.empty() ? std::wstring(L"새 카드를 입력하세요.") : sFileStatus;
		if (bConnected)
		{
			const auto Session = pDraftCoordinator->Session(*sDraftId);
			const bool bDirty = Session && Session->bDirty;
			// 초안 통지의 우선순위는 창 상태 바(save_state_text_)와 같다.
			if (DraftNotice && DraftNotice->sDraftId == *sDraftId &&
				(DraftNotice->bFailed || (bDirty && !bCardSaveFailed)))
			{
				sText = DraftNotice->sText;
			}
			else if (!sFileStatus.empty()) { sText = sFileStatus; }
			else if (bCardSaveFailed || bDirty)
			{
				sText = pynote::shell::ComposeSaveStateText(true, bDirty, bCardSaveFailed);
			}
			else
			{
				sText = L"저장됨";
				if (SavedAt && SavedAt->first == *sDraftId)
				{
					sText += L" " + pynote::shell::FormatClockTime(SavedAt->second);
					if (!sSavedFile.empty()) { sText += L" · 파일 " + sSavedFile; }
				}
			}
		}
		if (!_bForce && sText == sShownStatus) { return; }
		sShownStatus = sText;
		::SetWindowTextW(hStatusLabel, sText.c_str());
	}

	// 원본 self._error_reporter 자리다.
	void report_failure_(const wchar_t* _pszTitle, const std::wstring& _sMessage) const
	{
		if (DropReporter) { DropReporter(hEditor, _pszTitle, _sMessage); }
	}

	void report_open_failure_(const std::wstring& _sMessage) const
	{
		if (!bQuietOpen) { this->report_failure_(L"카드 열기 실패", _sMessage); }
	}

	// 카드 서비스 실패의 원본 str(error) 다. KeyError 는 문안을 작은따옴표로 감싼다.
	std::wstring card_error_(app::E_CARD_SERVICE_RESULT _eResult, const std::string& _sCardId,
		const std::optional<std::string>& _sBeforeCardId = std::nullopt) const
	{
		if (_eResult == app::E_CARD_SERVICE_RESULT::NotFound)
		{
			domain::S_CARD Card;
			if (pRepositories->GetCard(_sCardId, &Card) != storage::E_REPO_RESULT::Ok || Card.nDeletedAtUs)
			{
				return(L"'활성 카드가 아닙니다: " + wide(_sCardId) + L"'");
			}
			if (_sBeforeCardId)
			{
				return(L"'삽입 기준 카드가 현재 문서에 없습니다: " + wide(*_sBeforeCardId) + L"'");
			}
		}
		return(error_text(pDatabase->LastError()));
	}

	// 열 수 있는 카드를 읽는다. 없거나 삭제된 카드는 원본 open_card 의 첫 검사처럼 거절한다.
	bool live_card_(const std::string& _sCardId, domain::S_CARD* _pCard, bool _bReport) const
	{
		const auto eResult = pRepositories->GetCard(_sCardId, _pCard);
		if (eResult == storage::E_REPO_RESULT::Ok && !_pCard->nDeletedAtUs) { return(true); }
		if (_bReport)
		{
			this->report_open_failure_(
				eResult == storage::E_REPO_RESULT::Ok || eResult == storage::E_REPO_RESULT::NotFound ?
				L"'활성 카드가 아닙니다: " + wide(_sCardId) + L"'" : error_text(pDatabase->LastError()));
		}
		return(false);
	}

	// 초안을 여는 데 실패한 원본 예외의 문안이다.
	std::wstring open_draft_error_(const domain::S_CARD& _Card, app::E_DRAFT_OUTCOME _eOutcome) const
	{
		if (_eOutcome == app::E_DRAFT_OUTCOME::Corrupt)
		{
			std::vector<domain::S_DRAFT> Drafts;
			pRepositories->ListDrafts(_Card.sDocumentId, &Drafts);
			for (const domain::S_DRAFT& Draft : Drafts)
			{
				if (Draft.sCardId == _Card.sId)
				{
					return(L"recovery draft의 본문 해시가 일치하지 않습니다: " + wide(Draft.sId));
				}
			}
		}
		return(error_text(pDatabase->LastError()));
	}

	// 원본 can_leave_editor 의 조합 거부 문안이다.
	void report_composing_leave_()
	{
		pOwner->ShowNotice(L"저장 실패 — 한글 IME 조합을 확정한 뒤 다시 시도");
	}

	// 카드 생성·저장 완료 지점에서만 부른다. 통지 대상(창)이 다시 이 페이지를
	// 건드릴 수 있으므로 호출부의 상태 갱신이 끝난 자리에서 부른다.
	void notify_change() const
	{
		if (Notifier) { Notifier(); }
	}

	std::string editor_text() const
	{
		return(utf8(Editor.PlainText()));
	}

	std::int64_t cursor_position() const
	{
		return(static_cast<std::int64_t>(Editor.CursorPosition()));
	}

	void set_editor_text(const std::string& _sText)
	{
		bSynchronizing = true;
		const std::wstring Text = wide(_sText);
		// 커서는 끝이다. 본문보다 큰 위치는 컨트롤이 끝으로 자른다.
		Editor.LoadText(Text, Text.size());
		bSynchronizing = false;
		// 연결이 바뀌는 자리는 모두 여기를 지난다(본문을 두는 첫 입력 연결은 open_card 가 맡는다).
		this->refresh_footer_(true);
	}

	// ---- 카드 없는 편집면(원본 card_editor.py 의 _new_session) ----
	// 원본 _prepare_empty_surface: 빈 편집면으로 돌아가기 전에 NEW 초안을 확보한다. 남은 NEW 초안이
	// 있으면 최신 것을 잇는다. 실패하면 호출부가 지금 연결을 유지한다.
	bool prepare_empty_surface_()
	{
		if (sNewDraftId) { return(true); }
		try
		{
			const auto Opened = pDraftCoordinator->OpenNew(sDocumentId);
			if (Opened.eOutcome == app::E_DRAFT_OUTCOME::Ok && Opened.Session)
			{
				sNewDraftId = Opened.Session->sDraftId;
				return(true);
			}
		}
		catch (const std::exception&) {}
		DBGPRINT(L"빈 편집면 전환 전 NEW 초안 확보에 실패했습니다: document=%s", wide(sDocumentId).c_str());
		return(false);
	}

	// 원본 _load_empty_surface: NEW 초안의 글과 커서를 편집면에 올린다.
	void load_empty_surface_()
	{
		const auto Session = sNewDraftId ? pDraftCoordinator->Session(*sNewDraftId) : std::nullopt;
		this->set_editor_text(Session ? Session->sText : std::string{});
		if (Session)
		{
			Editor.SetCursorPosition(static_cast<std::size_t>(
				(std::max<std::int64_t>)(0, Session->nCursorPositionQchar)));
		}
	}

	// 원본 _release_new_backing. 첫 입력이 카드에 연결되면 행까지 버리고(못 버리면 놓기만 한다),
	// 카드를 열 때는 놓기만 해 저장된 행이 다음 빈 편집면에 돌아온다.
	void release_new_backing_(bool _bDiscard)
	{
		if (!sNewDraftId) { return; }
		if (!_bDiscard || pDraftCoordinator->DiscardSession(*sNewDraftId).eOutcome != app::E_DRAFT_OUTCOME::Ok)
		{
			if (_bDiscard) { DBGPRINT(L"카드 연결 뒤 NEW 초안 폐기에 실패했습니다"); }
			pDraftCoordinator->ReleaseSession(*sNewDraftId);
		}
		sNewDraftId.reset();
	}

	// 원본 _protect_empty_surface: 편집면의 글이 NEW 초안에 남아야 참이다. 조합 거부는 호출부가 먼저 본다.
	bool protect_empty_surface_()
	{
		// NEW 초안이 없는 것은 편집면이 없는 페이지(Init 전·Cleanup 뒤)뿐이어야 한다.
		if (!sNewDraftId) { return(!hEditor); }
		const auto Updated = pDraftCoordinator->UpdateSession(
			*sNewDraftId, this->editor_text(), this->cursor_position(), false);
		if (Updated.eOutcome != app::E_DRAFT_OUTCOME::Ok || !Updated.Session) { return(false); }
		if (!Updated.Session->bDirty) { return(true); }
		const auto Result = pDraftCoordinator->ProtectNow(*sNewDraftId);
		return(Result.eOutcome == app::E_DRAFT_OUTCOME::Ok || Result.eOutcome == app::E_DRAFT_OUTCOME::NoOp);
	}

	// 원본 _clear_editor(빈 카드 정리 제외): 놓은 카드 세션의 자리에 NEW 초안의 글을 올린다.
	// 부르기 전에 NEW 초안을 확보한다.
	void show_empty_surface_()
	{
		sDraftId.reset();
		sCurrentCardId.reset();
		bCardSaveFailed = false;
		FirstInput->ResetAfterAcceptedClose();
		this->load_empty_surface_();
		sFileStatus.clear();
		this->file_state_changed_();
	}

	// 원본 _cleanup_empty_card: 깨끗한 세션의 확정 본문이 비었으면 휴지통으로 보낸다. 조합 거부는 호출부
	// 몫이다. 지웠으면 _bDeleted. 실패는 false 로 알리되 이탈 경로는 그대로 떠난다.
	bool cleanup_empty_card_(const std::optional<app::S_DRAFT_SESSION>& _Session, bool& _bDeleted)
	{
		_bDeleted = false;
		if (!_Session || !_Session->sCardId || _Session->bDirty) { return(true); }
		try
		{
			domain::S_CARD Card;
			// 원본 card.body.strip() - 공백만 있는 본문은 비었다.
			if (pRepositories->GetCard(*_Session->sCardId, &Card) != storage::E_REPO_RESULT::Ok ||
				Card.nDeletedAtUs || !domain::C_PARAGRAPH_PARSER().IsZeroParagraphInput(Card.sBody)) { return(true); }
			if (CleanupObserved) { CleanupObserved(); }
			domain::S_CARD Deleted;
			_bDeleted = pCardService->SoftDelete(Card.sId, Card.sCurrentRevisionId, true, std::nullopt, &Deleted) ==
				app::E_CARD_SERVICE_RESULT::Ok;
			if (_bDeleted) { return(true); }
			DBGPRINT(L"빈 카드 정리가 거부됐지만 편집기 이탈을 계속합니다: card=%s", wide(*_Session->sCardId).c_str());
		}
		catch (const std::exception&)
		{
			DBGPRINT(L"빈 카드 정리 중 예외가 났지만 편집기 이탈을 계속합니다: card=%s", wide(*_Session->sCardId).c_str());
		}
		return(false);
	}

	app::E_CARD_SORT_MODE service_sort() const noexcept
	{
		switch (Projection->SortMode())
		{
		case domain::E_CARD_LIST_SORT_MODE::Position: return(app::E_CARD_SORT_MODE::Position);
		case domain::E_CARD_LIST_SORT_MODE::Capture: return(app::E_CARD_SORT_MODE::Capture);
		default: return(app::E_CARD_SORT_MODE::Recency);
		}
	}

	// 원본 DocumentPage.refresh(): 목록만 다시 읽는다. 스크롤은 새 내용 높이로 클램프만 된다
	// (결정 5 의 S1 몫). 원본 refresh() 는 모델을 리셋해 선택·현재를 비운다.
	// _bModelReset=false 는 원본이 refresh() 를 부르지 않고 행만 넣거나 고치는 자리다
	// (저장 = update_card, 열기·첫 입력 = add_cards/reveal_card) - 선택·현재가 남는다.
	bool refresh_cards(bool _bModelReset = true)
	{
		std::vector<domain::S_CARD> Cards;
		if (pCardService->ListActiveCards(sDocumentId, this->service_sort(), &Cards) !=
			app::E_CARD_SERVICE_RESULT::Ok) { return(false); }
		// S5: 원본 refresh() 의 두 메타 캐시를 같은 순서로 재계산한다(document_page.py:
		// 238~262) - 방금 읽은 카드 목록 기준, ListActiveCards 성공 뒤·CancelPendingBrowse
		// 앞이다(spec §3.4.2). 저장소 호출은 여기 한 곳뿐이고 그리기 경로에는 닿지 않는다
		// (PLAN-W4-0047/0061 의 1만 장 타이밍 게이트 보호). list_drafts 기반 dirty 재구축은
		// 아래 SetCards 뒤다.
		std::unordered_map<std::string, int> RevisionCounts;
		std::set<std::string> ReconstructionUnavailable;
		for (const domain::S_CARD& Card : Cards)
		{
			std::vector<domain::S_CARD_REVISION> Revisions;
			pRepositories->ListRevisions(Card.sId, &Revisions);
			RevisionCounts[Card.sId] = static_cast<int>(Revisions.size());
			bool bAvailable = true;
			pRepositories->OperationReconstructionAvailable(Card.sId, &bAvailable);
			if (!bAvailable) { ReconstructionUnavailable.insert(Card.sId); }
		}
		// CEILING: 10000장 갱신 = SQL 20000문(ListRevisions 가 본문까지 적재) — 파이썬
		// 동일, 상향 경로 = COUNT 전용 저장소 API(core 재개방, 별건)
		// CEILING: 결정 5 의 리셋→TakeDeltas 소비 전환은 F-04 가 트리거 자리를 대체하면서
		// 최적화 잔여로 남았다 — CAP-NC-010 은 이미 §3.4.2·§3.4.4 로 닫히므로 이 잔여는
		// 성능 개선 별건(W4 aggregate 이연, 이연검증대장 §3-9 S5 항 기록)
		// 조용하다 - 자체 무효화가 없고 바로 뒤따르는 리셋에 실린다(원본
		// set_cards(cards, revision_counts=...) 와 같은 접힘).
		CardList.SetRevisionCounts(std::move(RevisionCounts));
		// 원본은 modelAboutToBeReset 에서 취소한다 - 읽기가 성공한 뒤, 리셋 바로 앞이다.
		// 읽기가 실패하면 원본은 예외로 빠져나가 리셋에 닿지 않으므로 여기서도 취소하지 않는다.
		CardList.CancelPendingBrowse();
		Projection->SetCards(Cards);
		// 원본 refresh()(document_page.py:250~256): 남은 초안이 있는 카드는 "편집 중" 이다.
		std::vector<domain::S_DRAFT> Drafts;
		if (pRepositories->ListDrafts(sDocumentId, &Drafts) == storage::E_REPO_RESULT::Ok)
		{
			std::set<std::string> DraftCardIds;
			for (const domain::S_DRAFT& Draft : Drafts)
			{
				if (Draft.sCardId) { DraftCardIds.insert(*Draft.sCardId); }
			}
			for (const domain::S_CARD& Card : Cards)
			{
				Projection->SetCardDirty(Card.sId, DraftCardIds.contains(Card.sId));
			}
		}
		if (_bModelReset) { CardList.OnModelReset(); }
		else { CardList.OnProjectionChanged(); }
		// 리셋 뒤 - 원본의 넷째, 별도 set_reconstruction_unavailable_ids 호출과 같다.
		CardList.SetReconstructionUnavailableIds(std::move(ReconstructionUnavailable));
		// 원본 history.refresh() 자리. 숨은 동안의 변화는 ShowHistory 의 갱신이 대신한다.
		if (pOwner->IsHistoryVisible()) { History.Refresh(); }
		return(true);
	}

	// 원본 reveal_card(document_page.py:286~296) 등가 - 보이는 카드면 선택까지 옮기고
	// 화면에 들인다. 필터에 가려 행이 없으면 원본처럼 기존 선택·현재를 그대로 둔다.
	void select_current_card_()
	{
		if (!sCurrentCardId) { return; }
		// 원본과 같은 reveal_card 한 자리로 모은다 - 대기 중 휠 탐색 취소와 앵커 이동까지
		// 포함된다. 원본 _card_connected: 필터에 가려 행이 없으면 이력 대상만 이 카드로 바꾼다.
		if (!pOwner->RevealCard(*sCurrentCardId)) { History.SetCard(*sCurrentCardId); }
	}

	// 기동 복구 처분의 억제 판정(원본 main_window.py:1034 _startup_suppressed_card_ids). 복구
	// 상태를 건 앱은 "나중에" 로 고른 카드만 억제한다. 걸지 않은 페이지(질문 함수가 없는 구성)는
	// 후보 전건을 "나중에" 로 친 것과 같게 복원을 억제해 초안을 DB 에 보존한다.
	// nullopt = 후보 조회 저장소 실패(원본은 예외로 기동을 닫는다).
	std::optional<bool> editor_restore_suppressed(const std::string& _sCardId)
	{
		if (pRecovery) { return(pRecovery->LaterCardIds.contains(_sCardId)); }
		const auto Candidates = pDraftCoordinator->RecoveryCandidates(sDocumentId);
		if (Candidates.eOutcome != app::E_DRAFT_OUTCOME::Ok) { return(std::nullopt); }
		return(std::any_of(Candidates.Candidates.begin(), Candidates.Candidates.end(),
			[&_sCardId](const app::S_DRAFT_RECOVERY_CANDIDATE& _Candidate) { return(_Candidate.Draft.sCardId == _sCardId); }));
	}

	// 원본 _candidate_for_card(card_editor.py) - 이 문서의 후보 중 그 카드의 첫 초안.
	std::optional<app::S_DRAFT_RECOVERY_CANDIDATE> candidate_for_card_(const std::string& _sCardId)
	{
		const auto Result = pDraftCoordinator->RecoveryCandidates(sDocumentId);
		if (Result.eOutcome != app::E_DRAFT_OUTCOME::Ok) { return(std::nullopt); }
		for (const app::S_DRAFT_RECOVERY_CANDIDATE& Candidate : Result.Candidates)
		{
			if (Candidate.Draft.sCardId == _sCardId) { return(Candidate); }
		}
		return(std::nullopt);
	}

	// 원본 open_card(card_editor.py:230~252): 시작 때 정한 처분을 첫 진입에 한 번 쓰고, 처분이
	// 없는데 남은 초안이 있으면 그 자리에서 묻는다. "나중에" 는 열지 않는다.
	app::S_DRAFT_OPERATION_RESULT open_draft_(const domain::S_CARD& _Card)
	{
		std::optional<app::E_DRAFT_DISPOSITION> Disposition;
		if (auto Node = RecoveryDispositions.extract(_Card.sId)) { Disposition = Node.mapped(); }
		auto Opened = pDraftCoordinator->OpenCard(_Card, Disposition);
		// 처분 없이 NoOp 는 남은 초안이 있다는 뜻이다.
		if (Opened.eOutcome != app::E_DRAFT_OUTCOME::NoOp || Disposition) { return(Opened); }
		app::E_DRAFT_DISPOSITION eChoice = app::E_DRAFT_DISPOSITION::Later;
		if (pRecovery && pRecovery->Prompt)
		{
			const auto Candidate = this->candidate_for_card_(_Card.sId);
			if (!Candidate)
			{
				this->report_open_failure_(L"카드 draft의 복구 후보를 찾지 못했습니다.");
				return(Opened);
			}
			eChoice = pRecovery->Prompt(hEditor, *Candidate,
				C_DOCUMENT_PAGE::E_RECOVERY_CONTEXT::OpenCard);
		}
		if (eChoice == app::E_DRAFT_DISPOSITION::Later)
		{
			bRecoveryDeclined = true;
			return(Opened);
		}
		return(pDraftCoordinator->OpenCard(_Card, eChoice));
	}

	// 원본 open_card 의 꼬리(card_editor.py:254~262): 초안에서 이어 연 세션은 저장된 커서로
	// 옮기고 목록에 "편집 중" 을 건다.
	void apply_recovered_session_(const app::S_DRAFT_SESSION& _Session, bool _bReplaceEditor)
	{
		if (!sCurrentCardId || (!_Session.bDirty && _Session.nCursorPositionQchar == 0)) { return; }
		if (_bReplaceEditor)
		{
			Editor.SetCursorPosition(static_cast<std::size_t>(
				(std::max<std::int64_t>)(0, _Session.nCursorPositionQchar)));
		}
		if (!_Session.bDirty || Projection->IsCardDirty(*sCurrentCardId)) { return; }
		Projection->SetCardDirty(*sCurrentCardId, true);
		CardList.NotifyCardDirtyChanged(*sCurrentCardId);
	}

	// 원본 detach_session_quietly(card_editor.py:579~593): 묻지 않고 초안을 보호한 뒤 확정 없이
	// 세션만 놓는다. 보호가 거부되면(조합 중·쓰기 실패) 지금 세션을 그대로 둔다. 비운 카드는 정리한다.
	bool detach_session_quietly_()
	{
		if (!sDraftId) { return(true); }
		if (!pOwner->Protect() || !this->prepare_empty_surface_()) { return(false); }
		const auto Session = pDraftCoordinator->Session(*sDraftId);
		pDraftCoordinator->ReleaseSession(*sDraftId);
		bool bDeleted = false;
		this->cleanup_empty_card_(Session, bDeleted);
		this->show_empty_surface_();
		if (bDeleted)
		{
			this->refresh_cards();
			this->notify_change();
		}
		return(true);
	}

	// 원본은 성공한 열기마다 card_connected -> _card_connected -> reveal_card 가 돌아, 연 카드
	// 한 장만 현재·선택으로 남기고 화면에 들인다. _bReveal=false 는 그 예외다 - Shift 를 쥔
	// 클릭의 열기(C_CARD_LIST::OpenKeepsSelection)만 넘긴다.
	// 카드 id 는 값으로 받는다 - 이탈 중의 빈 카드 정리가 목록을 다시 읽어 호출부의 문자열이 바뀔 수 있다.
	bool open_card(const std::string _sCardId, bool _bReplaceEditor, bool _bReveal = true)
	{
		bRecoveryDeclined = false;
		// 원본 open_card: 없는 카드·삭제 카드는 지금 카드를 떠나기 전에 알린다. 첫 입력의 연결
		// (_bReplaceEditor=false)은 원본이 open_card 를 거치지 않는다.
		domain::S_CARD Card;
		if (_bReplaceEditor && !this->live_card_(_sCardId, &Card, true)) { return(false); }
		// 원본 can_leave_editor: 조합 중에는 다른 카드로 갈아타지 않는다 - 연결 전 빈 편집면의
		// 조합도 같다. 같은 카드 다시 열기는 떠나는 것이 아니고, 본문을 바꾸지 않는 연결
		// (_bReplaceEditor=false)은 첫 입력이 만든 카드를 잇는 자리라 지난다.
		if (_bReplaceEditor && this->composing_() && !(sDraftId && sCurrentCardId == _sCardId))
		{
			this->report_composing_leave_();
			::SetFocus(hEditor);
			return(false);
		}
		// 같은 카드를 다시 여는 것도 "열기" 다 - 원본은 이 경우에도 card_connected 를 다시 emit 해
		// (card_editor.py:192~196) _card_connected -> reveal_card -> cancel_pending_browse 로
		// 잔여 각이 0 이 된다. 이 갈래는 refresh_cards() 도 아래 명시 취소도 지나가지 않으므로
		// 여기서 직접 부른다(spec §3.4.4).
		if (sDraftId && sCurrentCardId == _sCardId)
		{
			if (_bReveal) { this->select_current_card_(); }
			CardList.CancelPendingBrowse();
			::SetFocus(hEditor);
			return(true);
		}
		if (sDraftId)
		{
			if (pOwner->RequestLeave() == app::E_LEAVE_RESULT::Denied) { return(false); }
		}
		// 원본 open_card: 카드 없는 편집면은 보호한 뒤 넘어간다. 첫 입력의 연결(_bReplaceEditor=false)은
		// 원본이 open_card 를 거치지 않는다.
		else if (_bReplaceEditor && !this->protect_empty_surface_()) { return(false); }
		// 이탈 상자가 도는 동안 바뀔 수 있어 다시 읽는다.
		if (!this->live_card_(_sCardId, &Card, _bReplaceEditor)) { return(false); }
		const auto Opened = this->open_draft_(Card);
		if (Opened.eOutcome != app::E_DRAFT_OUTCOME::Ok || !Opened.Session)
		{
			// NoOp 는 복구 질문의 "나중에" 다 - 원본도 조용하다.
			if (_bReplaceEditor && Opened.eOutcome != app::E_DRAFT_OUTCOME::Ok &&
				Opened.eOutcome != app::E_DRAFT_OUTCOME::NoOp)
			{
				this->report_open_failure_(this->open_draft_error_(Card, Opened.eOutcome));
			}
			return(false);
		}
		// 첫 입력의 연결은 카드 초안이 글을 받은 뒤에 NEW 초안을 버린다(synchronize_editor).
		if (_bReplaceEditor) { this->release_new_backing_(false); }
		sDraftId = Opened.Session->sDraftId;
		sCurrentCardId = Card.sId;
		// 앞 카드의 저장 실패 표시를 넘겨받지 않는다.
		bCardSaveFailed = false;
		// 원본 card_opened -> "나중에" 억제 해제(main_window.py:497).
		if (pRecovery) { pRecovery->LaterCardIds.erase(Card.sId); }
		if (_bReplaceEditor) { this->set_editor_text(Opened.Session->sText); }
		// 새로 만들어진 카드는 이 갱신 뒤에야 프로젝션에 들어온다 - 선택은 그 다음이다.
		// 원본의 열기는 모델을 리셋하지 않는다.
		this->refresh_cards(false);
		this->apply_recovered_session_(*Opened.Session, _bReplaceEditor);
		// 원본 reveal_card: press·Enter 가 현재를 먼저 잡았어도 다중 선택을 접고 행을 화면에 들인다.
		if (_bReveal) { this->select_current_card_(); }
		// 원본은 성공한 열기의 끝에서 잔여 각이 0 이 된다 - card_connected -> _card_connected ->
		// reveal_card -> cancel_pending_browse 사슬이다(card_editor.py:247, document_page.py:887~892).
		// 네이티브에는 그 신호 사슬이 없으므로 여기서 명시로 부른다(refresh_cards 가 S5 에서
		// 델타 소비로 바뀌어도 이 관측은 그대로 남는다).
		CardList.CancelPendingBrowse();
		// 원본 _card_connected: 카드가 연결되면 결속 대기는 사라진다.
		Pending.reset();
		sFileStatus.clear();
		this->file_state_changed_();
		// 본문을 바꾸지 않는 연결(첫 입력)은 포커스도 두어야 한다 - 포커스가 떠나며 확정된
		// 조합에서 연결할 때 포커스를 도로 빼앗게 된다.
		if (_bReplaceEditor)
		{
			::SetFocus(hEditor);
			// 원본 open_card 끝의 _check_external_change_on_open. 누름 처리와 창 생성 도중에 상자를
			// 열지 않도록 다음 틱에 본다.
			CardList.PostDeferred([this, sCardId = Card.sId]() { this->check_external_change_(sCardId); });
		}
		this->refresh_footer_(true);
		return(true);
	}

	// 원본 _release_editor_session_if_card_removed(document_page.py:929~936) +
	// card_editor.release_session_for_removed_card(:419~435).
	void release_if_removed_()
	{
		if (!sDraftId) { return; }
		const auto Session = pDraftCoordinator->Session(*sDraftId);
		if (!Session || !Session->sCardId) { return; }
		domain::S_CARD Card;
		const auto eResult = pRepositories->GetCard(*Session->sCardId, &Card);
		if (eResult == storage::E_REPO_RESULT::Ok && !Card.nDeletedAtUs) { return; }
		// 원본은 보호 실패를 경고만 하고 계속한다.
		if (Session->bDirty) { pOwner->Protect(); }
		this->discard_session_for_deleted_card_();
	}

	// 원본 card_editor.discard_session_for_deleted_card(:619~632)다. 더티 보호는 없다 - 초안은
	// 이미 SoftDelete 에 discard 로 넘겼고, 여기서 다시 보호하면 사용자가 버리기로 한 초안이
	// 복구 후보로 남는다(W4 S4 spec §3.3.7). NEW 초안을 확보하지 못하면 연결을 유지한다.
	void discard_session_for_deleted_card_()
	{
		if (!sDraftId || !this->prepare_empty_surface_()) { return; }
		pDraftCoordinator->ReleaseSession(*sDraftId);
		this->show_empty_surface_();
	}

	// 원본 _body_for_drag(document_page.py:969~976). 1) 편집기에 연결된 카드면 편집기 평문
	// (더티 여부를 보지 않는다) 2) 프로젝션 본문 3) 저장소 조회 4) 빈 문자열.
	// 1) 이 더티 버퍼를 실제로 돌려주게 만드는 편집기 쪽 반쪽은 W6 다(PLAN-W6-0011).
	std::string body_for_drag_(const std::string& _sCardId)
	{
		if (sDraftId && sCurrentCardId && *sCurrentCardId == _sCardId)
		{
			return(this->editor_text());
		}
		const std::optional<std::size_t> nRow = Projection->RowForCard(_sCardId);
		const domain::S_CARD* pCard = nRow ? Projection->CardAt(*nRow) : nullptr;
		if (pCard) { return(pCard->sBody); }
		domain::S_CARD Card;
		if (pRepositories->GetCard(_sCardId, &Card) != storage::E_REPO_RESULT::Ok)
		{
			return(std::string{});
		}
		return(Card.sBody);
	}

	// ---- 파일 결속(원본 document_page.py·card_editor.py 의 결속 부분) ----
	void file_state_changed_()
	{
		this->refresh_footer_();
		if (FileStateChanged) { FileStateChanged(); }
	}

	void show_file_status_(std::wstring _sText)
	{
		sFileStatus = std::move(_sText);
		this->file_state_changed_();
	}

	void report_(const wchar_t* _pszTitle, const std::wstring& _sText) const
	{
		if (FilePrompts.ReportError) { FilePrompts.ReportError(hEditor, _pszTitle, _sText); }
	}

	std::optional<domain::S_FILE_BINDING> binding_of_(const std::string& _sCardId) const
	{
		domain::S_FILE_BINDING Binding;
		if (pRepositories->GetFileBinding(_sCardId, &Binding) != storage::E_REPO_RESULT::Ok) { return(std::nullopt); }
		return(Binding);
	}

	// 편집면에 연결된 카드의 결속이다.
	std::optional<domain::S_FILE_BINDING> connected_binding_() const
	{
		if (!sDraftId || !sCurrentCardId) { return(std::nullopt); }
		return(this->binding_of_(*sCurrentCardId));
	}

	bool sync_file_(const domain::S_CARD& _Card, bool _bForce, bool _bInteractive, app::S_FILE_SYNC_RESULT* _pResult)
	{
		if (app::SyncFile(*pRepositories, _Card, { _bForce, _bInteractive }, &now_us,
			&pynote::platform::EncodeSystemAnsiStrict, BindingFiles, _pResult)) { return(true); }
		*_pResult = { app::E_FILE_SYNC_OUTCOME::Failed, utf8(L"결속 정보를 읽거나 쓰지 못했습니다.") };
		return(false);
	}

	// 원본 _sync_binding_after_save·_apply_sync_status. 대화형이 아니면 외부 변경을 묻지 않고 파일을
	// 그대로 둔다. 카드는 이미 저장됐으므로 여기 실패는 저장 결과를 바꾸지 않는다.
	void sync_binding_after_save_(const domain::S_CARD& _Card, bool _bInteractive)
	{
		const auto Binding = this->binding_of_(_Card.sId);
		if (!Binding) { return; }
		const std::wstring sName = file_name_of(Binding->sPath);
		app::S_FILE_SYNC_RESULT Result;
		this->sync_file_(_Card, false, _bInteractive, &Result);
		if (Result.eOutcome == app::E_FILE_SYNC_OUTCOME::ExternalChange && _bInteractive)
		{
			const auto eChoice = FilePrompts.AskExternalChange ?
				FilePrompts.AskExternalChange(hEditor, sName) : C_DOCUMENT_PAGE::E_EXTERNAL_CHOICE::Cancel;
			// 상자가 도는 동안 이 카드가 닫혔을 수 있다.
			if (bCleaned || sCurrentCardId != _Card.sId) { return; }
			if (eChoice == C_DOCUMENT_PAGE::E_EXTERNAL_CHOICE::Overwrite)
			{
				this->sync_file_(_Card, true, true, &Result);
			}
			else if (eChoice == C_DOCUMENT_PAGE::E_EXTERNAL_CHOICE::Reload)
			{
				// 다시 읽지 못하면 그 사유 문구를 남긴다.
				if (this->reload_from_file_(*Binding))
				{
					this->show_file_status_(L"카드 저장됨 · 파일에서 다시 읽음 " + sName + L" — Ctrl+S 로 확정");
				}
				return;
			}
		}
		if (Result.eOutcome == app::E_FILE_SYNC_OUTCOME::Failed)
		{
			this->show_file_status_(L"카드 저장됨 · 파일 쓰기 실패 — 다시 시도: " + error_text(Result.sError));
		}
		else if (Result.eOutcome == app::E_FILE_SYNC_OUTCOME::ExternalChange)
		{
			this->show_file_status_(L"카드 저장됨 · 파일이 외부에서 변경되어 되쓰지 않았습니다");
		}
		else
		{
			sSavedFile = sName;
			this->refresh_footer_();
		}
	}

	// 원본 _reload_from_file - 파일 본문을 편집면에 올려 더티 세션으로 둔다. 파일은 건드리지 않는다.
	bool reload_from_file_(const domain::S_FILE_BINDING& _Binding)
	{
		if (!sDraftId) { return(false); }
		std::vector<std::uint8_t> Bytes;
		bool bFound = false;
		if (!BindingFiles.ReadAllBytes(_Binding.sPath, &Bytes, &bFound) || !bFound)
		{
			this->show_file_status_(L"파일을 다시 읽지 못했습니다: " + file_name_of(_Binding.sPath));
			return(false);
		}
		app::S_DETECTED_TEXT Detected;
		if (!app::DetectText(Bytes, &pynote::platform::DecodeSystemAnsiStrict, &Detected))
		{
			this->show_file_status_(L"파일을 텍스트로 해석하지 못해 다시 읽지 않았습니다.");
			return(false);
		}
		bSynchronizing = true;
		Editor.LoadText(wide(Detected.sText), 0);
		bSynchronizing = false;
		this->synchronize_editor({ E_TEXT_INPUT_SOURCE::None, 0 });
		return(true);
	}

	// 원본 _check_external_change_on_open.
	void check_external_change_(const std::string& _sCardId)
	{
		if (bCleaned || !sDraftId || sCurrentCardId != _sCardId) { return; }
		const auto Binding = this->binding_of_(_sCardId);
		if (!Binding || !Binding->sSyncedHash) { return; }
		const std::wstring sName = file_name_of(Binding->sPath);
		std::vector<std::uint8_t> Bytes;
		bool bFound = false;
		if (!BindingFiles.ReadAllBytes(Binding->sPath, &Bytes, &bFound))
		{
			this->show_file_status_(L"결속 파일을 읽지 못했습니다: " + error_text(BindingFiles.LastError()));
			return;
		}
		if (!bFound)
		{
			this->show_file_status_(L"결속 파일이 없습니다 — 다음 저장에서 다시 만듭니다: " + sName);
			return;
		}
		if (app::HashBytes(Bytes) == *Binding->sSyncedHash) { return; }
		if (!FilePrompts.AskReloadChanged || !FilePrompts.AskReloadChanged(hEditor, sName)) { return; }
		if (!bCleaned && sCurrentCardId == _sCardId) { this->reload_from_file_(*Binding); }
	}

	// 원본 _promote_pending_binding - 첫 카드에 결속 대기를 붙인다. 파일은 아직 쓰지 않는다.
	void promote_pending_(const std::string& _sCardId)
	{
		if (!Pending) { return; }
		const S_PENDING Taken = *std::exchange(Pending, std::nullopt);
		domain::S_FILE_BINDING Binding;
		Binding.sCardId = _sCardId;
		Binding.sPath = Taken.Binding.sPath;
		Binding.sPathKey = Taken.sPathKey;
		Binding.sEncoding = Taken.Binding.sEncoding;
		Binding.bBom = Taken.Binding.bBom;
		Binding.eNewline = Taken.Binding.eNewline;
		Binding.bTrailingNewline = Taken.Binding.bTrailingNewline;
		Binding.nBoundAtUs = now_us();
		if (pRepositories->UpsertFileBinding(Binding) != storage::E_REPO_RESULT::Ok)
		{
			this->report_(L"파일 열기 실패", file_name_of(Binding.sPath) + L": 파일 결속을 저장하지 못했습니다.");
		}
	}

	// 원본 can_leave_editor(protect_now=True).
	bool leave_gate_()
	{
		return(pOwner->Protect() && pOwner->CanLeave() != app::E_LEAVE_RESULT::Denied);
	}

	app::E_LEAVE_RESULT approved_(app::E_LEAVE_RESULT _eResult)
	{
		// 원본 DocumentPage.can_leave_editor 는 승인하면 결속 대기를 버린다.
		Pending.reset();
		return(_eResult);
	}

	// 원본 _create_card_from_file - 파일 본문으로 카드 한 장을 만든다.
	std::optional<std::string> create_card_from_file_(const std::wstring& _sName, const std::string& _sText)
	{
		std::vector<domain::S_CARD> Created;
		if (pCardService->CreateCards(sDocumentId, _sText, domain::E_CAPTURE_OPERATION_SOURCE::Import,
			false, std::nullopt, &Created) != app::E_CARD_SERVICE_RESULT::Ok)
		{
			this->report_(L"파일 열기 실패", _sName + L": 카드를 만들지 못했습니다.");
			return(std::nullopt);
		}
		if (Created.size() != 1)
		{
			this->report_(L"파일 열기 실패", _sName + L": 카드가 정확히 한 장 생성되지 않았습니다.");
			return(std::nullopt);
		}
		this->refresh_cards(false);
		this->notify_change();
		return(Created.front().sId);
	}

	// 원본 _import_rejected_file - 결속할 수 없는 파일은 사본 가져오기만 된다. 파일은 건드리지 않는다.
	bool import_rejected_file_(const std::wstring& _sName, const std::string& _sPath,
		const std::vector<std::uint8_t>& _Bytes)
	{
		if (!FilePrompts.AskCopyImport || !FilePrompts.AskCopyImport(hEditor, _sName)) { return(false); }
		const domain::C_PARAGRAPH_PARSER Parser;
		const app::C_IMPORT_PIPELINE Pipeline(Parser, &pynote::platform::DecodeSystemAnsi);
		app::S_IMPORT_PREPARATION Preparation;
		if (Pipeline.PrepareFromBytes(_sPath, _Bytes, &Preparation) != app::E_IMPORT_RESULT::Ok)
		{
			this->report_(L"파일 열기 실패", _sName + L": 가져올 비어 있지 않은 문단이 없습니다.");
			return(false);
		}
		if (bCleaned || !this->leave_gate_()) { return(false); }
		const auto sCardId = this->create_card_from_file_(_sName, Preparation.sText);
		return(sCardId && pOwner->OpenCard(*sCardId));
	}

	// 편집 컨트롤의 본문 변경 통지를 받는 자리다.
	void synchronize_editor(const S_TEXT_CHANGE& _Change)
	{
		if (bSynchronizing || bCleaned) { return; }
		const std::string sText = this->editor_text();
		const std::int64_t nCursor = this->cursor_position();
		const bool bPaste = _Change.eSource == E_TEXT_INPUT_SOURCE::Paste;
		if (!sDraftId)
		{
			// 원본 _sync_empty_backing: 카드 없는 글의 모든 변경을 NEW 초안에 적는다. 조합 중에는
			// 붙여넣기만 적는다.
			this->sync_composing_();
			if (sNewDraftId && (!Editor.IsComposing() || bPaste))
			{
				pDraftCoordinator->UpdateSession(*sNewDraftId, sText, nCursor, bPaste);
			}
			if (_Change.eSource == E_TEXT_INPUT_SOURCE::None || _Change.nAddedChars == 0) { return; }
			// 확정과 다음 조합이 함께 온 통지는 조합이 닫히는 확정에서 카드를 만든다.
			if (Editor.IsComposing() && !bPaste) { return; }
			if (domain::C_PARAGRAPH_PARSER().IsZeroParagraphInput(sText)) { return; }
			const auto eSource = bPaste ? domain::E_CAPTURE_OPERATION_SOURCE::Paste : domain::E_CAPTURE_OPERATION_SOURCE::Typing;
			auto Captured = FirstInput->OnMeaningfulInsertion(sText, eSource);
			// 원본 _connect_pending_card(card_editor.py:1085~1089): 연결을 기다리던 카드가 그사이 지워졌으면
			// 잊고 같은 입력에서 새 카드를 만든다. 빈 편집면의 "이미 연결됨" 은 앞선 연결이 실패한 것이다.
			if (Captured.eEffect == app::E_FIRST_INPUT_EFFECT::AlreadyConnected && Captured.sConnectedCardId)
			{
				domain::S_CARD Waiting;
				const auto eWaiting = pRepositories->GetCard(*Captured.sConnectedCardId, &Waiting);
				if (eWaiting == storage::E_REPO_RESULT::NotFound ||
					(eWaiting == storage::E_REPO_RESULT::Ok && Waiting.nDeletedAtUs))
				{
					FirstInput->ResetAfterAcceptedClose();
					Captured = FirstInput->OnMeaningfulInsertion(sText, eSource);
				}
			}
			if (Captured.eEffect == app::E_FIRST_INPUT_EFFECT::CreationFailed) { return; }
			// 원본 _card_created: 결속 대기는 연결보다 먼저 새 카드에 붙인다.
			if (Captured.eEffect == app::E_FIRST_INPUT_EFFECT::ConnectCreatedCard && Captured.sConnectedCardId)
			{
				this->promote_pending_(*Captured.sConnectedCardId);
			}
			if (Captured.sConnectedCardId && !this->open_card(*Captured.sConnectedCardId, false)) { return; }
			if (Captured.sConnectedCardId) { this->notify_change(); }
		}
		if (!sDraftId) { return; }
		// 원본 inputMethodEvent 는 본문을 반영하기 전에 조합 상태를 알린다. 조합 중 붙여넣기로 방금
		// 연결된 초안도 여기서 조합 상태를 넘겨받는다(원본 _connect_pending_card 의 was_composing).
		this->sync_composing_();
		// 원본 _sync_session: 새 편집은 파일 상태 문구를 "편집 중" 으로 덮는다.
		sFileStatus.clear();
		const auto Updated = pDraftCoordinator->UpdateSession(*sDraftId, sText, nCursor, bPaste);
		// 방금 연결한 카드 초안이 글을 받았다 - NEW 초안을 버린다(원본 _connect_pending_card 의 순서).
		this->release_new_backing_(true);
		if (Updated.eOutcome != app::E_DRAFT_OUTCOME::Ok) { return; }
		if (sCurrentCardId)
		{
			// S5: 값이 실제로 바뀔 때만 통지한다 - synchronize_editor 는 카드가 더티인 동안
			// 매 키 입력마다 같은 true 를 재도장하므로, 가드가 없으면 매 키 입력마다 로그·
			// 재도장이 뜬다(spec §3.4.4, "이 가드는 선택이 아니다"). core 자체 가드
			// (SetCardDirty 의 if(before==dirty)return;) 는 *값*만 지키지 이 통지를 대신
			// 못 낸다.
			const bool bDirty = Updated.Session && Updated.Session->bDirty;
			const bool bWasDirty = Projection->IsCardDirty(*sCurrentCardId);
			Projection->SetCardDirty(*sCurrentCardId, bDirty);
			if (bWasDirty != bDirty) { CardList.NotifyCardDirtyChanged(*sCurrentCardId); }
		}
		if (Updated.Session && Updated.Session->bDirty) { SavedAt.reset(); }
		// 원본 _sync_session(card_editor.py:969~972): 확정본과 같아졌으면 저장할 것이 없다 - 카드 저장 실패
		// 표시를 풀고, 아래 상태 자리와 창 상태 바를 함께 갱신한다.
		if (bCardSaveFailed && Updated.Session && !Updated.Session->bDirty)
		{
			bCardSaveFailed = false;
			this->file_state_changed_();
			return;
		}
		this->refresh_footer_();
	}

	// ---- 닫기 조작·조합 중 이탈 거부(W5 S4·S2) ----
	// 조합 상태의 원천은 편집면이다. Cleanup 뒤에는 hEditor 가 비어 조합 중이 아니다.
	bool composing_() const
	{
		return(hEditor && Editor.IsComposing());
	}

	// 원본 set_ime_composing 자리 - 저장 거부와 idle 보호 취소는 코디네이터가 소유한다.
	void sync_composing_()
	{
		const std::optional<std::string>& sTarget = sDraftId ? sDraftId : sNewDraftId;
		if (sTarget) { pDraftCoordinator->SetImeComposing(*sTarget, this->composing_()); }
	}

	// 원본 protect_now 의 저장 절반이다. 조합 거부는 호출부(Protect)가 먼저 본다.
	bool protect_draft_()
	{
		if (!sDraftId) { return(this->protect_empty_surface_()); }
		const auto Session = pDraftCoordinator->Session(*sDraftId);
		if (!Session || !Session->bDirty) { return(true); }
		// 원본 protect_now 는 먼저 _sync_session 을 돌린다 - 글자 없이 옮긴 커서까지 적는다.
		pDraftCoordinator->UpdateSession(*sDraftId, this->editor_text(), this->cursor_position(), false);
		const auto Result = pDraftCoordinator->ProtectNow(*sDraftId);
		return(Result.eOutcome == app::E_DRAFT_OUTCOME::Ok || Result.eOutcome == app::E_DRAFT_OUTCOME::NoOp);
	}

	// 원본 _restore_focus_after_close·_focus_editor_slot: 지금 한 번, 다음 틱에 한 번 더 둔다.
	void focus_editor_now_and_later_()
	{
		const HWND hTarget = hEditor;
		::SetFocus(hTarget);
		CardList.PostDeferred([hTarget]() { ::SetFocus(hTarget); });
	}

	// 원본 show_cards: 이력 화면에서 카드 화면(두 pane)으로 돌아온다. 포커스는 호출부가 둔다.
	void show_cards_()
	{
		::ShowWindow(History.Hwnd(), SW_HIDE);
		::ShowWindow(hListHost, SW_SHOW);
		::ShowWindow(hEditorHost, SW_SHOW);
	}

	// 편집면에 얹는 페이지 몫이다 - 마우스 뒤로 버튼(원본 mousePressEvent)과 조합 상태의 전달
	// (원본 inputMethodEvent). 컨트롤은 건드리지 않는다. 연결된 카드가 없거나 조합 중이면 뒤로
	// 버튼은 기본 처리에 맡긴다(원본 _closes_by_shortcut).
	static LRESULT CALLBACK EditorSubclass(
		HWND _hWnd, UINT _uMessage, WPARAM _wParam, LPARAM _lParam,
		UINT_PTR _nId, DWORD_PTR _nReference)
	{
		auto* pState = reinterpret_cast<S_STATE*>(_nReference);
		if (_uMessage == WM_NCDESTROY) { ::RemoveWindowSubclass(_hWnd, &S_STATE::EditorSubclass, _nId); }
		else if (_uMessage == WM_XBUTTONDOWN)
		{
			// 원본은 단추를 가리기 전에 누름 자체가 편집면에 클릭 포커스를 준다.
			::SetFocus(_hWnd);
			if (GET_XBUTTON_WPARAM(_wParam) == XBUTTON1 && pState->sDraftId && !pState->composing_())
			{
				pState->pOwner->CloseEditor();
				return(TRUE);
			}
		}
		const LRESULT nResult = ::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam);
		// 조합 글자만 바뀌는 메시지는 본문 변경 통지가 없으므로 컨트롤이 처리한 뒤 여기서 넘긴다.
		if (_uMessage == WM_IME_COMPOSITION || _uMessage == WM_IME_ENDCOMPOSITION) { pState->sync_composing_(); }
		return(nResult);
	}

	// ---- 파일 드롭(W5 S5) ----
	// 원본 _handle_files_dropped(document_page.py:633~738). 검증·중복 제거·판독 상한·보고 문구는
	// core 가져오기 실행기가 소유하고 여기서는 이탈 게이트·목록·연결을 잇는다.
	void import_dropped_files(const std::vector<std::wstring>& _Paths)
	{
		if (bCleaned || _Paths.empty()) { return; }
		app::S_DROP_IMPORT_REQUEST Request;
		Request.sWindowId = sWorkspaceId;
		Request.sDocumentId = sDocumentId;
		Request.sCorrelationId = "drop-" + std::to_string(++nDropSequence);
		for (const std::wstring& sPath : _Paths)
		{
			Request.Candidates.push_back({ utf8(sPath), drop_path_key(sPath) });
		}
		const domain::C_PARAGRAPH_PARSER Parser;
		const app::C_IMPORT_PIPELINE Pipeline(Parser, &pynote::platform::DecodeSystemAnsi);
		std::vector<domain::S_CARD> Created;
		// 원본 can_leave_editor(protect_now=True) - 조합 중이면 거부하고, 더티 초안은 보호한 뒤 승인을 받는다.
		const app::DropLeaveGate Gate = [this](bool)
			{
				// 조합 중이면 세션이 없어도 거부한다.
				if (Editor.IsComposing() || (sDraftId && !pOwner->Protect())) { return(false); }
				return(pOwner->CanLeave() != app::E_LEAVE_RESULT::Denied);
			};
		const app::C_DROP_IMPORT_COORDINATOR Coordinator(Pipeline, &inspect_drop_path,
			&pynote::platform::ReadFileBounded, Gate,
			app::MakeDropImportCardCreator(*pCardService, *pDatabase, Parser, &Created));
		const app::S_DROP_IMPORT_EXECUTION Execution = Coordinator.Execute(Coordinator.Prepare(Request));

		if (!Created.empty())
		{
			// 원본 card_model.add_cards 와 content_changed 다 - 목록은 리셋하지 않는다.
			this->refresh_cards(false);
			this->notify_change();
		}
		std::vector<std::string> ConnectionErrors;
		if (Execution.ePostAction == app::E_DROP_IMPORT_POST_ACTION::ConnectOnlyCreated)
		{
			// 원본 open_card: 카드 화면으로 돌아와 행을 먼저 드러낸 뒤 연다. 새 초안의 커서는 0 이다.
			if (pOwner->IsHistoryVisible()) { pOwner->FocusCardList(); }
			pOwner->RevealCard(Execution.CreatedCardIds.front());
			// 원본 except BaseException 자리 - 연결 중 예외도 드롭 대상 COM 호출 밖으로 내보내지 않는다.
			bool bOpened = false;
			// 열기 실패는 드롭 보고 한 장에 실린다(원본 _deferred_open_errors) - 따로 띄우지 않는다.
			bQuietOpen = true;
			try { bOpened = this->open_card(Execution.CreatedCardIds.front(), true); }
			catch (const std::exception&) { bOpened = false; }
			bQuietOpen = false;
			if (bOpened) { Editor.SetCursorPosition(0); }
			else { ConnectionErrors.push_back(utf8(L"생성한 카드를 편집면에 연결하지 못했습니다.")); }
		}
		else if (Execution.ePostAction == app::E_DROP_IMPORT_POST_ACTION::RevealLastCreated)
		{
			// 여러 장이면 편집면에 연결하지 않고 마지막 성공 카드만 선택·표시한다.
			pOwner->RevealCard(Execution.CreatedCardIds.back());
		}
		const auto Report = app::BuildDropImportReport(Execution, ConnectionErrors);
		if (Report && DropReporter)
		{
			DropReporter(hEditor, wide(Report->sTitle), wide(Report->sMessage));
		}
	}

	// 편집 pane 의 저장·취소 단추를 창의 메뉴 명령(IDM_SAVE_CARD·IDM_BACK)과 같은 경로로 보낸다.
	// 서브클래스 id 는 4 이고 Cleanup() 이 걷는다.
	static LRESULT CALLBACK EditorHostSubclass(
		HWND _hWnd, UINT _uMessage, WPARAM _wParam, LPARAM _lParam,
		UINT_PTR, DWORD_PTR _nReference)
	{
		auto* pState = reinterpret_cast<S_STATE*>(_nReference);
		if (pState && _uMessage == WM_COMMAND && _lParam && HIWORD(_wParam) == BN_CLICKED)
		{
			const HWND hFrom = reinterpret_cast<HWND>(_lParam);
			const UINT nCommand = hFrom == pState->hSaveButton ? IDM_SAVE_CARD :
				hFrom == pState->hCancelButton ? IDM_BACK : 0;
			if (nCommand != 0)
			{
				::SendMessageW(::GetAncestor(_hWnd, GA_ROOT), WM_COMMAND, MAKEWPARAM(nCommand, 0), 0);
				return(0);
			}
		}
		return(::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam));
	}

	// hListHost 는 CMain 이 만들고 여러 문서를 거쳐 재사용하는 장수 pane 이다 - 페이지가
	// 만들지도 부수지도 않으므로 WM_NCDESTROY 자동 해제를 쓸 수 없다. 제거는 Cleanup() 이
	// 명시로 한다(spec §3.1.5, ratified departure). 서브클래스 id 는 2 다. 자식 컨트롤의
	// WM_COMMAND 만 가로채고 나머지는 그대로 DefSubclassProc 로 흘려보낸다.
	static LRESULT CALLBACK ListHostSubclass(
		HWND _hWnd, UINT _uMessage, WPARAM _wParam, LPARAM _lParam,
		UINT_PTR, DWORD_PTR _nReference)
	{
		auto* pState = reinterpret_cast<S_STATE*>(_nReference);
		if (pState && _uMessage == WM_COMMAND)
		{
			const UINT nId = LOWORD(_wParam);
			const UINT nCode = HIWORD(_wParam);
			if (nId == IDC_DOCUMENT_SORT_COMBO && nCode == CBN_SELCHANGE)
			{
				static constexpr domain::E_CARD_LIST_SORT_MODE Modes[] = {
					domain::E_CARD_LIST_SORT_MODE::Recency,
					domain::E_CARD_LIST_SORT_MODE::Position,
					domain::E_CARD_LIST_SORT_MODE::Capture };
				const int nIndex = static_cast<int>(
					::SendMessageW(pState->hSortCombo, CB_GETCURSEL, 0, 0));
				if (nIndex >= 0 && static_cast<std::size_t>(nIndex) < std::size(Modes))
				{
					pState->pOwner->SetSortMode(Modes[nIndex]);
				}
				return(0);
			}
			if (nId == IDC_DOCUMENT_SOURCE_FILTER && nCode == CBN_SELCHANGE)
			{
				const int nIndex = static_cast<int>(
					::SendMessageW(pState->hSourceFilter, CB_GETCURSEL, 0, 0));
				pState->pOwner->SetSourceFilter(source_filter_for_index(nIndex));
				return(0);
			}
			if (nId == IDC_DOCUMENT_TRASH_BUTTON && nCode == BN_CLICKED)
			{
				pState->pOwner->OpenCardTrash();
				return(0);
			}
		}
		return(::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam));
	}
};

C_DOCUMENT_PAGE::C_DOCUMENT_PAGE() : m_pState(std::make_unique<S_STATE>())
{
	m_pState->pOwner = this;
}

C_DOCUMENT_PAGE::~C_DOCUMENT_PAGE() { this->Cleanup(); }

bool C_DOCUMENT_PAGE::Init(
	HINSTANCE _hInstance, HWND _hListHost, HWND _hEditorHost,
	storage::C_DATABASE& _Database, storage::C_REPOSITORIES& _Repositories,
	app::C_CARD_SERVICE& _CardService, app::C_DRAFT_COORDINATOR& _DraftCoordinator,
	app::C_SAVE_COORDINATOR& _SaveCoordinator, std::string _sWorkspaceId,
	std::string _sDocumentId, LeavePrompt _LeavePrompt)
{
	if (!_hInstance || !::IsWindow(_hListHost) || !::IsWindow(_hEditorHost) ||
		_sWorkspaceId.empty() || _sDocumentId.empty()) { return(false); }
	m_sDocumentId = _sDocumentId;
	auto& State = *m_pState;
	// 재채움 경로(외부 문서 소멸 뒤)는 Cleanup 한 페이지를 같은 객체로 다시 연다.
	// Cleanup 이 남긴 표식과 잔여 식별자를 여기서 걷지 않으면 Layout·Cleanup 이
	// 즉시 반환하고 이전 문서의 선택이 새 문서로 새어 든다.
	State.bCleaned = false;
	State.bSynchronizing = false;
	State.bCardSaveFailed = false;
	State.DraftNotice.reset();
	State.SavedAt.reset();
	State.sShownStatus.clear();
	State.sDraftId.reset();
	State.sCurrentCardId.reset();
	State.Pending.reset();
	State.sFileStatus.clear();
	State.sNewDraftId.reset();
	// 새 페이지의 출처 필터는 "모두" 다 - 앞 문서의 값이 남으면 새 콤보와 어긋난다.
	State.eSourceFilter.reset();
	State.hInstance = _hInstance;
	State.hListHost = _hListHost;
	State.hEditorHost = _hEditorHost;
	State.pDatabase = &_Database;
	State.pRepositories = &_Repositories;
	State.pCardService = &_CardService;
	State.pDraftCoordinator = &_DraftCoordinator;
	State.pSaveCoordinator = &_SaveCoordinator;
	State.sWorkspaceId = std::move(_sWorkspaceId);
	State.sDocumentId = std::move(_sDocumentId);
	// 원본 _create_page(main_window.py:493~496): 이 문서의 카드에 정해 둔 처분만 넘긴다.
	State.RecoveryDispositions.clear();
	if (State.pRecovery)
	{
		for (const auto& [sCardId, eDisposition] : State.pRecovery->Dispositions)
		{
			domain::S_CARD Card;
			if (_Repositories.GetCard(sCardId, &Card) == storage::E_REPO_RESULT::Ok &&
				Card.sDocumentId == State.sDocumentId)
			{
				State.RecoveryDispositions.emplace(sCardId, eDisposition);
			}
		}
	}
	State.LeavePrompt = std::move(_LeavePrompt);
	State.Projection = std::make_unique<domain::C_CARD_LIST_PROJECTION>();
	State.CardList.Bind(*State.Projection);
	// 원본은 생성 시점에 apply_settings() 로 장치 설정을 건다 - 새 창도 영속된 값에서 시작한다.
	State.Projection->SetMultiSelectionEnabled(State.bMultiSelectionEnabled);
	State.FirstInput = std::make_unique<app::C_FIRST_INPUT_CAPTURE>(
		_CardService, *State.Projection, State.sDocumentId);
	// 원본은 생성 시점에 정책 미리보기 줄 수를 모델에 건다(document_page.py:89~111).
	// 정책 행이 없거나 CHECK 를 어기면 기동을 닫는 것은 앱 수준(CApplication::validate_policy)
	// 의 일이라 여기서는 프로젝션 기본값(3)으로 계속한다.
	const auto Policy = pynote::shell::LoadDataPolicy(_Database);
	if (Policy)
	{
		State.Projection->SetPreviewLineCount(
			static_cast<std::size_t>((std::max<std::int64_t>)(1, Policy->nPreviewLines)));
	}
	RECT CardListRect{ 0, 0, 1, 1 };
	if (!State.CardList.Create(_hListHost, CardListRect, nullptr,
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL, WS_EX_CLIENTEDGE,
		static_cast<UINT>(IDC_DOCUMENT_CARD_LIST)))
	{
		this->Cleanup();
		return(false);
	}
	State.CardList.SetActivateHandler([&State]() { State.pOwner->OpenSelectedCard(); });
	// 원본 card_open_requested -> _open_card. 클릭·메뉴 열기도 연 카드를 다시 선택해 보인다.
	State.CardList.SetOpenCardHandler([&State](const std::string& _sCardId)
		{ State.open_card(_sCardId, true, !State.CardList.OpenKeepsSelection()); });
	State.CardList.SetEmptyAreaClickHandler([&State]() { State.pOwner->OnEmptyAreaClicked(); });
	State.CardList.SetDeleteHandler([&State](std::vector<std::string> _CardIds)
		{ State.pOwner->DeleteCards(_CardIds); });
	// 원본 _browse_card(document_page.py:443~456).
	State.CardList.SetBrowseCardHandler([&State](const std::string& _sCardId)
		{
			// 성공하면 편집면이 가져간 포커스를 목록으로 되돌린다 - 그러지 않으면 이어지는
			// 방향키 탐색이 편집기 커서 이동으로 새어 나간다.
			if (State.open_card(_sCardId, true))
			{
				::SetFocus(State.CardList.m_hWnd);
				return(true);
			}
			// 실패(이탈 거부·카드 소멸·초안 열기 실패)면 선택 복원은 core CompleteOpen 몫이고
			// 여기서는 포커스만 편집면에 둔다(원본 _focus_editor_slot 은 무조건이다).
			::SetFocus(State.hEditor);
			return(false);
		});
	// 원본 self.editor.card_id 자리. 네이티브는 초안 세션이 늘 카드를 들고 있어
	// (sDraftId 와 sCurrentCardId 가 함께 서고 함께 진다) 세션 유무로 판정한다.
	State.CardList.SetEditorCardProvider([&State]() -> std::optional<std::string>
		{ return(State.sDraftId ? State.sCurrentCardId : std::nullopt); });
	// ---- W4 S4 드래그 앤 드롭 배선 ----
	// 원본 card_move_requested -> _move_card.
	State.CardList.SetMoveCardHandler([&State](const std::string& _sCardId,
		const std::optional<std::string>& _sBeforeCardId)
		{ State.pOwner->MoveCard(_sCardId, _sBeforeCardId); });
	// 원본 card_delete_dropped -> _delete_dragged_card.
	State.CardList.SetDeleteDroppedHandler([&State](const std::string& _sCardId)
		{ State.pOwner->DeleteDraggedCard(_sCardId); });
	// 원본 drag_started -> _show_delete_drop_zone(_card_id, token). 첫 인자는 원본 시그니처
	// 그대로 받아 두고 쓰지 않는다 - 오버레이는 카드마다 달라지지 않는다.
	State.CardList.SetDragStartedHandler([&State](const std::string&,
		domain::CardDragSessionToken _nToken) { State.CardList.ArmDeleteZone(_nToken); });
	// 원본 drag_finished -> _hide_delete_drop_zone(token).
	State.CardList.SetDragFinishedHandler([&State](domain::CardDragSessionToken)
		{ State.CardList.DisarmDeleteZone(); });
	// 원본 set_drag_body_provider(self._body_for_drag)(document_page.py:209).
	State.CardList.SetDragBodyProvider([&State](const std::string& _sCardId)
		{ return(State.body_for_drag_(_sCardId)); });
	// S5 정렬/출처 필터/휴지통 스트립 - hListHost 의 자식이다(CardList 와 같은
	// 자리, spec §3.1.1). 높이는 일부러 넉넉하다 - CBS_DROPDOWNLIST 의 높이 인자는 열린
	// 드롭다운의 최대 폭이지 닫힌 상자만이 아니다(spec §3.1.3). Layout() 이 실제 위치를
	// 잡는다.
	State.hSortCombo = ::CreateWindowExW(0, L"COMBOBOX", L"",
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST,
		0, 0, 1, 24 + 3 * 20, _hListHost,
		reinterpret_cast<HMENU>(IDC_DOCUMENT_SORT_COMBO), _hInstance, nullptr);
	State.hSourceFilter = ::CreateWindowExW(0, L"COMBOBOX", L"",
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST,
		0, 0, 1, 24 + 6 * 20, _hListHost,
		reinterpret_cast<HMENU>(IDC_DOCUMENT_SOURCE_FILTER), _hInstance, nullptr);
	State.hTrashButton = ::CreateWindowExW(0, L"BUTTON", L"카드 휴지통",
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
		0, 0, 1, 1, _hListHost,
		reinterpret_cast<HMENU>(IDC_DOCUMENT_TRASH_BUTTON), _hInstance, nullptr);
	// 원본은 작업 화면 전체를 이력 화면으로 바꾼다 - 두 pane 의 공통 부모 아래에 둔다.
	State.HistoryService = std::make_unique<app::C_HISTORY_SERVICE>(_Database, _Repositories, &now_us, &NewUuid);
	// pane 이 각각 최상위 창인 구성(공통 부모 없음)에는 이력 화면을 두지 않는다.
	const HWND hCommon = ::GetParent(_hListHost);
	const bool bHistory = !hCommon || State.History.Create(_hInstance, hCommon, *State.HistoryService, _Database);
	const bool bFindBar = State.FindBar.Init(_hEditorHost, State.Editor, IDC_DOCUMENT_FIND, IDC_DOCUMENT_REPLACE);
	State.hFind = bFindBar ? State.FindBar.FindHwnd() : nullptr;
	State.hReplace = bFindBar ? State.FindBar.ReplaceHwnd() : nullptr;
	State.FindBar.SetLayoutHandler([this]() { this->Layout(); });
	RECT EditorRect{ 0, 0, 1, 1 };
	State.hEditor = State.Editor.Create(_hEditorHost, EditorRect, nullptr,
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL, WS_EX_CLIENTEDGE,
		static_cast<UINT>(IDC_DOCUMENT_EDITOR));
	// 정리한 페이지를 다시 열 때도 걸리도록 Init 마다 건다.
	State.Editor.SetContentChangedHandler([&State](const S_TEXT_CHANGE& _Change)
		{ State.synchronize_editor(_Change); });
	State.Editor.SetFilesDroppedHandler([&State](const std::vector<std::wstring>& _Paths)
		{ State.import_dropped_files(_Paths); });
	// 편집면 아래 줄. 저장·취소는 연결 카드가 생길 때까지 꺼 둔다(원본 _set_editor_enabled(False)).
	const auto create_footer = [&](const wchar_t* _pClass, const wchar_t* _pText, DWORD _nStyle, UINT _nId)
		{
			return(::CreateWindowExW(0, _pClass, _pText, WS_CHILD | WS_VISIBLE | _nStyle, 0, 0, 1, 1,
				_hEditorHost, reinterpret_cast<HMENU>(static_cast<UINT_PTR>(_nId)), _hInstance, nullptr));
		};
	State.hStatusLabel = create_footer(L"STATIC", L"", SS_LEFT | SS_CENTERIMAGE | SS_NOPREFIX | SS_ENDELLIPSIS,
		IDC_DOCUMENT_STATUS);
	State.hCancelButton = create_footer(L"BUTTON", L"취소", WS_TABSTOP | WS_DISABLED | BS_PUSHBUTTON,
		IDC_DOCUMENT_CANCEL);
	State.hSaveButton = create_footer(L"BUTTON", L"저장 Ctrl+S", WS_TABSTOP | WS_DISABLED | BS_PUSHBUTTON,
		IDC_DOCUMENT_SAVE);
	// 카드 목록 소유 tooltips 창 - 스트립 3개는 서브클래스 자동 표시, 카드 목록은 트래킹
	// 형이다(spec §3.2.7~8, decision H-4: 진짜 shower/hider 를 이 Init 이 직접 건다).
	State.hTooltip = ::CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASS, nullptr,
		TTS_ALWAYSTIP | TTS_NOPREFIX, 0, 0, 0, 0, _hListHost, nullptr, _hInstance, nullptr);
	if (!State.hSortCombo || !State.hSourceFilter || !State.hTrashButton ||
		!bHistory || !State.hFind || !State.hReplace || !State.hEditor ||
		!State.hStatusLabel || !State.hCancelButton || !State.hSaveButton ||
		!::SetWindowSubclass(State.hEditorHost, &S_STATE::EditorHostSubclass, 4,
			reinterpret_cast<DWORD_PTR>(&State)) ||
		// hListHost 는 CMain 이 만든 장수 pane 이다 - 이 컨트롤들의 WM_COMMAND 를 가로챌
		// 서브클래스는 페이지가 직접 건다(spec §3.1.5). 재-Init 에서 다시 걸어도 무해하다
		// (SetWindowSubclass 가 참조 데이터를 그 자리에서 갱신한다).
		!::SetWindowSubclass(State.hListHost, &S_STATE::ListHostSubclass, 2,
			reinterpret_cast<DWORD_PTR>(&State)))
	{
		this->Cleanup();
		return(false);
	}
	// 창이 부서질 때(WM_NCDESTROY) 스스로 걷힌다.
	if (!::SetWindowSubclass(State.hEditor, &S_STATE::EditorSubclass, 3,
		reinterpret_cast<DWORD_PTR>(&State)))
	{
		this->Cleanup();
		return(false);
	}
	// 앞 문서가 이력 화면에서 끝났으면 pane 이 숨어 있다. 이력 화면 객체는 다시 쓰므로 앞 문서의
	// 카드를 비운다(원본은 문서마다 새 HistoryView 다).
	::ShowWindow(_hListHost, SW_SHOW);
	::ShowWindow(_hEditorHost, SW_SHOW);
	State.History.SetPendingCard(std::string{});
	State.History.SetDocument(State.sDocumentId);
	State.History.SetDestructivePreflight(MakeHistoryLeavePreflight(*this));
	// 원본 _card_restored: 목록을 다시 읽고 변경을 알린다. 편집기 세션은 다시 읽지 않는다.
	State.History.SetCardRestored([&State](const domain::S_CARD&)
		{
			State.refresh_cards();
			State.notify_change();
		});
	// 항목 순서는 부록 A-1/A-2 그대로다(index = enum order, 기본 선택은 둘 다 0).
	for (const wchar_t* pItem : { L"최근 활동순", L"현재 문서 순서", L"최초 기록 순서" })
	{
		::SendMessageW(State.hSortCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(pItem));
	}
	for (const wchar_t* pItem :
		{ L"모든 출처", L"직접 입력", L"붙여넣기", L"혼합", L"가져오기", L"복구" })
	{
		::SendMessageW(State.hSourceFilter, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(pItem));
	}
	::SendMessageW(State.hSortCombo, CB_SETCURSEL, 0, 0);
	::SendMessageW(State.hSourceFilter, CB_SETCURSEL, 0, 0);
	if (State.hTooltip)
	{
		::SetWindowPos(State.hTooltip, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
		// 6~7줄 툴팁이 \n 에서 실제로 줄바꿈하려면 필요하다 - 없으면 한 줄로 접힌다.
		::SendMessageW(State.hTooltip, TTM_SETMAXTIPWIDTH, 0, 400);
		auto add_subclass_tool = [&State](HWND _hControl, const wchar_t* _pText)
			{
				TTTOOLINFOW Info{};
				// 이 앱은 Common Controls v6 매니페스트 의존이 없다(구 클래식 comctl32 로드,
				// spec §3.2.8) - sizeof(TTTOOLINFOW) 는 v6 이후 늘어난 필드(lParam 등)까지
				// 포함해 구 DLL 이 TTM_ADDTOOL/TTM_GETTOOLINFO 를 조용히 실패시킨다. V1
				// 크기만 쓴다(fix1 F10 — 들여쓰기 정리).
				Info.cbSize = TTTOOLINFOW_V1_SIZE;
				Info.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
				Info.hwnd = State.hListHost;
				Info.uId = reinterpret_cast<UINT_PTR>(_hControl);
				Info.lpszText = const_cast<wchar_t*>(_pText);
				::SendMessageW(State.hTooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&Info));
			};
		add_subclass_tool(State.hSortCombo,
			L"카드를 최근 활동, 현재 문서 순서 또는 최초 기록 순서로 정렬");
		add_subclass_tool(State.hSourceFilter, L"선택한 입력 출처의 카드만 표시");
		add_subclass_tool(State.hTrashButton, L"삭제한 카드를 확인하고 복구하거나 완전 삭제");
		// CEILING: 꺼진 창은 마우스 통지를 받지 않아 원본과 달리 연결 카드가 없으면 뜨지 않는다.
		add_subclass_tool(State.hCancelButton,
			L"편집기를 닫으며 변경을 자동 저장한다. 저장 실패 시에만 저장/버리기/계속 편집을 묻는다");
		add_subclass_tool(State.hSaveButton, L"초안을 카드에 확정하고 새 리비전을 만든다");
		// 카드 목록 자신의 툴팁은 트래킹 형이다 - hover 콜백이 위치·본문을 직접 민다.
		TTTOOLINFOW Tracked{};
		Tracked.cbSize = TTTOOLINFOW_V1_SIZE;
		Tracked.uFlags = TTF_TRACK | TTF_ABSOLUTE;
		Tracked.hwnd = State.hListHost;
		Tracked.uId = reinterpret_cast<UINT_PTR>(State.CardList.m_hWnd);
		Tracked.lpszText = const_cast<wchar_t*>(L"");
		::SendMessageW(State.hTooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&Tracked));
		// 진짜 shower/hider - 이 Init 이 직접 건다(decision H-4: comctl32 툴팁은 비모달이라
		// TrackPopupMenu/DoDragDrop 과 달리 어떤 페이지 픽스처에서도 안전하다, spec §3.2.7).
		State.CardList.SetTooltipShower(
			[&State](std::size_t, const std::wstring& _sText, POINT _Screen)
			{
				TTTOOLINFOW Info{};
				// 이 앱은 Common Controls v6 매니페스트 의존이 없다(구 클래식 comctl32 로드,
				// spec §3.2.8) - sizeof(TTTOOLINFOW) 는 v6 이후 늘어난 필드(lParam 등)까지
				// 포함해 구 DLL 이 TTM_ADDTOOL/TTM_GETTOOLINFO 를 조용히 실패시킨다. V1
				// 크기만 쓴다(fix1 F10 — 들여쓰기 정리).
				Info.cbSize = TTTOOLINFOW_V1_SIZE;
				Info.hwnd = State.hListHost;
				Info.uId = reinterpret_cast<UINT_PTR>(State.CardList.m_hWnd);
				std::wstring sText = _sText;
				Info.lpszText = sText.data();
				::SendMessageW(State.hTooltip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&Info));
				::SendMessageW(State.hTooltip, TTM_TRACKPOSITION, 0, MAKELPARAM(_Screen.x, _Screen.y));
				::SendMessageW(State.hTooltip, TTM_TRACKACTIVATE, TRUE, reinterpret_cast<LPARAM>(&Info));
			});
		State.CardList.SetTooltipHider(
			[&State]()
			{
				TTTOOLINFOW Info{};
				// 이 앱은 Common Controls v6 매니페스트 의존이 없다(구 클래식 comctl32 로드,
				// spec §3.2.8) - sizeof(TTTOOLINFOW) 는 v6 이후 늘어난 필드(lParam 등)까지
				// 포함해 구 DLL 이 TTM_ADDTOOL/TTM_GETTOOLINFO 를 조용히 실패시킨다. V1
				// 크기만 쓴다(fix1 F10 — 들여쓰기 정리).
				Info.cbSize = TTTOOLINFOW_V1_SIZE;
				Info.hwnd = State.hListHost;
				Info.uId = reinterpret_cast<UINT_PTR>(State.CardList.m_hWnd);
				::SendMessageW(State.hTooltip, TTM_TRACKACTIVATE, FALSE, reinterpret_cast<LPARAM>(&Info));
			});
	}
	if (!State.refresh_cards()) { this->Cleanup(); return(false); }
	app::C_WORKSPACE_STATE_STORE Store(_Database, _Repositories, State.sWorkspaceId);
	app::S_DOCUMENT_UI_STATE UiState;
	if (Store.LoadDocumentUiState(State.sDocumentId, &UiState) != storage::E_REPO_RESULT::Ok)
	{
		this->Cleanup();
		return(false);
	}
	State.Projection->SetSortMode(UiState.eSortMode);
	if (!State.refresh_cards()) { this->Cleanup(); return(false); }
	// 복원된 모드를 콤보 표시에 맞춘다 - CB_SETCURSEL 은 CBN_SELCHANGE 를 보내지 않으므로
	// 재귀 호출이 없다(측정: investigation §3-6, spec §3.1.9).
	::SendMessageW(State.hSortCombo, CB_SETCURSEL,
		static_cast<WPARAM>(sort_combo_index(UiState.eSortMode)), 0);
	if (UiState.sSelectedCardId)
	{
		const auto nRow = State.Projection->RowForCard(*UiState.sSelectedCardId);
		if (nRow)
		{
			State.Projection->SelectVisibleCard(*UiState.sSelectedCardId,
				domain::E_CARD_SELECTION_INTENT::Replace);
			State.CardList.EnsureVisible(*nRow);
		}
	}
	// 결정 4: 영속 좌표계는 파이썬과 같은 픽셀이다. 선택 복원 뒤에 덮어쓰는 순서까지
	// 원본과 같다(main_window.py:985~991).
	State.CardList.ScrollToPixel(static_cast<int>((std::min<std::int64_t>)(
		(std::numeric_limits<int>::max)(),
		(std::max<std::int64_t>)(0, UiState.nListScrollPosition))));
	// 원본 CardEditor.__init__ -> _open_empty_surface: 카드 없는 편집면은 NEW 초안이 받치고, 남은
	// 글이 있으면 묻지 않고 올린다.
	if (!State.prepare_empty_surface_()) { this->Cleanup(); return(false); }
	State.load_empty_surface_();
	if (UiState.sEditorCardId)
	{
		const auto Suppressed = State.editor_restore_suppressed(*UiState.sEditorCardId);
		if (!Suppressed) { this->Cleanup(); return(false); }
		domain::S_CARD EditorCard;
		const auto eCard = State.pRepositories->GetCard(*UiState.sEditorCardId, &EditorCard);
		if (eCard != storage::E_REPO_RESULT::Ok && eCard != storage::E_REPO_RESULT::NotFound)
		{
			this->Cleanup();
			return(false);
		}
		// 원본 main_window.py:992~998: LATER 억제 카드가 아니고 카드가 살아 있을 때만 편집기를
		// 복원한다. 사라진·삭제된 카드는 복원만 건너뛴다(창 생성 실패가 아니다).
		if (!*Suppressed && eCard == storage::E_REPO_RESULT::Ok && !EditorCard.nDeletedAtUs)
		{
			const bool bOpened = State.open_card(*UiState.sEditorCardId, true);
			// 복구 질문에서 "나중에" 를 고른 것은 실패가 아니다 - 빈 편집면으로 페이지를 세운다.
			if (!bOpened && !State.bRecoveryDeclined) { this->Cleanup(); return(false); }
			if (bOpened && UiState.nEditorCursorQchar)
			{
				State.Editor.SetCursorPosition(static_cast<std::size_t>(
					(std::max<std::int64_t>)(0, *UiState.nEditorCursorQchar)));
			}
		}
	}
	State.refresh_footer_(true);
	this->Layout();
	::SetFocus(State.hEditor);
	return(true);
}

void C_DOCUMENT_PAGE::SetChangeNotifier(ChangeNotifier _Notifier)
{
	m_pState->Notifier = std::move(_Notifier);
}

void C_DOCUMENT_PAGE::SetDragDeletePrompt(DragDeletePrompt _Prompt)
{
	m_pState->DragDelete = std::move(_Prompt);
}

void C_DOCUMENT_PAGE::SetContextMenuExecutor(std::function<UINT(HMENU, POINT)> _Executor)
{
	// 컨트롤로 그대로 넘긴다 - 페이지는 스스로 설치하지 않고 셸만 이 함수를 부른다.
	m_pState->Editor.SetContextMenuExecutor(_Executor);
	m_pState->CardList.SetContextMenuExecutor(std::move(_Executor));
}

void C_DOCUMENT_PAGE::SetEditorDisplaySettings(const std::wstring& _sFontFamily, int _nFontPointSize,
	double _dLineSpacing)
{
	// 원본 apply_settings 의 편집면 몫이다. 0 이하 줄 간격은 무시한다.
	m_pState->Editor.SetEditorFont(_sFontFamily, _nFontPointSize);
	m_pState->Editor.SetLineSpacing(_dLineSpacing);
}

void C_DOCUMENT_PAGE::SetDragRunner(
	std::function<HRESULT(IDataObject*, IDropSource*, DWORD, DWORD*)> _Runner)
{
	// 메뉴 실행기와 같은 전달자다 - 페이지는 스스로 설치하지 않는다(fix1).
	m_pState->Editor.SetDragRunner(_Runner);
	m_pState->CardList.SetDragRunner(std::move(_Runner));
}

void C_DOCUMENT_PAGE::SetDropErrorReporter(DropErrorReporter _Reporter)
{
	m_pState->DropReporter = std::move(_Reporter);
}

void C_DOCUMENT_PAGE::SetRevealObserver(RevealObserver _Observer)
{
	m_pState->Revealed = std::move(_Observer);
}

void C_DOCUMENT_PAGE::SetHistoryBoxes(HistoryRestoreConfirm _Confirm, HistoryFailureNotice _Notice)
{
	m_pState->History.SetRestoreConfirm(std::move(_Confirm));
	m_pState->History.SetFailureNotice(std::move(_Notice));
}

void C_DOCUMENT_PAGE::ForwardThemeChange(UINT _uMessage)
{
	for (const HWND hChild : { m_pState->CardList.m_hWnd, m_pState->hEditor, m_pState->History.Hwnd() })
	{
		if (::IsWindow(hChild)) { ::SendMessageW(hChild, _uMessage, 0, 0); }
	}
}

void C_DOCUMENT_PAGE::SetRenderServices(d2d::C_D2D_DEVICE* _pDevice,
	d2d::C_D2D_BRUSH_CACHE* _pBrushCache, d2d::C_D2D_TEXT* _pText)
{
	m_pState->CardList.AttachRenderServices(_pDevice, _pBrushCache, _pText);
	m_pState->Editor.AttachRenderServices(_pDevice, _pBrushCache, _pText);
}

void C_DOCUMENT_PAGE::SetDisplaySettings(const S_CARD_LIST_DISPLAY& _Display)
{
	m_pState->CardList.SetDisplaySettings(_Display);
}

void C_DOCUMENT_PAGE::SetPreviewLineCount(std::int64_t _nLines)
{
	auto& State = *m_pState;
	const auto nLines = static_cast<std::size_t>((std::max<std::int64_t>)(1, _nLines));
	if (State.bCleaned || !State.Projection || State.Projection->PreviewLineCount() == nLines) { return; }
	State.CardList.CancelPendingBrowse();
	State.Projection->SetPreviewLineCount(nLines);
	State.CardList.OnModelReset();
}

bool C_DOCUMENT_PAGE::PreTranslateMessage(MSG* _pMessage)
{
	if (!_pMessage || !m_pState->hEditor) { return(false); }
	// 이력 화면의 Tab 순환과 목록 복사는 이력 화면이 받는다(보이지 않으면 아무것도 소비하지 않는다).
	if (m_pState->History.PreTranslateMessage(_pMessage)) { return(true); }
	// 선택이 있는 Esc 는 선택만 푼다(원본 ShortcutOverride). 액셀러레이터(IDM_BACK)보다 먼저 받는다.
	if (_pMessage->message == WM_KEYDOWN && _pMessage->hwnd == m_pState->hEditor &&
		_pMessage->wParam == VK_ESCAPE && m_pState->Editor.CollapseSelection())
	{
		return(true);
	}
	if (_pMessage->message == WM_KEYDOWN && _pMessage->hwnd == m_pState->hEditor &&
		_pMessage->wParam == VK_RETURN && (::GetKeyState(VK_CONTROL) & 0x8000))
	{
		// 출처가 None 이라 빈 편집면에서는 카드를 만들지 않는다. 어떤 상태든 소비한다.
		m_pState->Editor.InsertText(L"\n", E_TEXT_INPUT_SOURCE::None);
		return(true);
	}
	// Esc/Alt+Left 는 여기서 처리하지 않는다 - 원본(main_window.py:855~860 back_action)이
	// 창 수준 단축키라 액셀러레이터(IDM_BACK -> OnBack -> RequestLeave) 단일 경로가 정본이다.
	// 여기서도 처리하면 거부된 leave 가 액셀러레이터로 흘러 프롬프트가 두 번 뜬다.
	return(false);
}

bool C_DOCUMENT_PAGE::Protect()
{
	// 원본 protect_now·_protect_empty_surface: 조합 중에는 쓰지 않으며 보호 성공이 아니다.
	if (m_pState->composing_())
	{
		m_pState->report_composing_leave_();
		return(false);
	}
	return(m_pState->protect_draft_());
}

app::E_LEAVE_RESULT C_DOCUMENT_PAGE::CanLeave()
{
	// 원본 can_leave_editor: 조합 중이면 더티 여부와 무관하게 대화상자 없이 거부한다. 연결 전 빈
	// 편집면의 조합도 같다(_protect_empty_surface).
	if (m_pState->composing_())
	{
		m_pState->report_composing_leave_();
		return(app::E_LEAVE_RESULT::Denied);
	}
	const std::optional<std::string> sDraftId = m_pState->sDraftId;
	// 원본 can_leave_editor: 카드 세션이 없으면 묻지 않고 빈 편집면을 보호한다.
	if (!sDraftId)
	{
		return(m_pState->protect_empty_surface_() ?
			m_pState->approved_(app::E_LEAVE_RESULT::ApprovedClean) : app::E_LEAVE_RESULT::Denied);
	}
	const auto Session = m_pState->pDraftCoordinator->Session(*sDraftId);
	if (!Session) { return(app::E_LEAVE_RESULT::Denied); }
	// 깨끗한 세션은 승인만 한다(원본 can_leave_editor: session.dirty 가 아니면 True) - 세션을 여기서
	// 풀면 앱 종료의 persist(승인 뒤)가 편집기 카드를 잃는다(실측 2026-08-21 D-04: 재시작 복원 실패).
	if (!Session->bDirty) { return(m_pState->approved_(app::E_LEAVE_RESULT::ApprovedClean)); }
	E_LEAVE_CHOICE eChoice = E_LEAVE_CHOICE::Cancel;
	if (m_pState->LeavePrompt) { eChoice = m_pState->LeavePrompt(m_pState->hEditor); }
	else
	{
		int nChoice = IDCANCEL;
		{
			const C_THREAD_MODAL_GUARD Guard(m_pState->hEditor);
			nChoice = ::MessageBoxW(m_pState->hEditor,
				L"변경 내용을 저장하고 편집을 닫으시겠습니까?", L"NoteEx",
				MB_YESNOCANCEL | MB_ICONQUESTION);
		}
		eChoice = nChoice == IDYES ? E_LEAVE_CHOICE::Save :
			nChoice == IDNO ? E_LEAVE_CHOICE::Discard : E_LEAVE_CHOICE::Cancel;
	}
	if (eChoice == E_LEAVE_CHOICE::Cancel) { ::SetFocus(m_pState->hEditor); return(app::E_LEAVE_RESULT::Denied); }
	if (eChoice == E_LEAVE_CHOICE::Save)
	{
		// 셸의 질문은 먼저 저장하고, 그 발행이 창의 문서를 바꿀 수 있다 - 연결이 풀린 것은 실패가 아니다.
		if (!this->Save()) { ::SetFocus(m_pState->hEditor); return(app::E_LEAVE_RESULT::Denied); }
		return(m_pState->approved_(app::E_LEAVE_RESULT::ApprovedAfterSave));
	}
	// 버리기는 원본도 승인 단계에서 세션을 버리고 빈 편집면으로 간다(can_leave_editor 의 else 분기).
	// NEW 초안을 확보한 뒤에만 버린다. 버린 세션은 더티였으므로 빈 카드 정리는 없다.
	if (!m_pState->prepare_empty_surface_() ||
		m_pState->pDraftCoordinator->DiscardSession(*sDraftId).eOutcome != app::E_DRAFT_OUTCOME::Ok)
	{
		return(app::E_LEAVE_RESULT::Denied);
	}
	m_pState->show_empty_surface_();
	return(m_pState->approved_(app::E_LEAVE_RESULT::ApprovedClean));
}

app::E_LEAVE_RESULT C_DOCUMENT_PAGE::RequestLeave()
{
	// 원본 request_close → can_leave_editor(protect_now=True): 더티 세션은 프롬프트 전에 초안을 보호하고
	// 보호 실패면 이탈을 거부한다(깨끗한 세션은 ProtectNow 가 NoOp). 참가자 승인(CanLeave)에는 이 단계가
	// 없다(원본 can_leave_open_pages 는 protect_now 기본값 False).
	if (m_pState->sDraftId && !this->Protect()) { ::SetFocus(m_pState->hEditor); return(app::E_LEAVE_RESULT::Denied); }
	const auto Result = this->CanLeave();
	if (Result == app::E_LEAVE_RESULT::Denied) { return(Result); }
	bool bDeleted = false;
	if (m_pState->sDraftId)
	{
		// 원본 _release_clean_session: NEW 초안 확보 -> 저장된 초안 행 폐기(남으면 그 카드를 다시 열 수
		// 없다) -> 빈 카드 정리 -> 빈 편집면.
		const auto Session = m_pState->pDraftCoordinator->Session(*m_pState->sDraftId);
		if (!m_pState->prepare_empty_surface_() ||
			m_pState->pDraftCoordinator->DiscardSession(*m_pState->sDraftId).eOutcome != app::E_DRAFT_OUTCOME::Ok)
		{
			return(app::E_LEAVE_RESULT::Denied);
		}
		m_pState->cleanup_empty_card_(Session, bDeleted);
		m_pState->show_empty_surface_();
	}
	// 원본 card_deleted -> _card_deleted: 목록을 다시 읽고 다른 창에 알린다.
	if (bDeleted) { m_pState->refresh_cards(); }
	this->FocusCardList();
	if (bDeleted) { m_pState->notify_change(); }
	return(Result);
}

bool C_DOCUMENT_PAGE::PersistState(const std::optional<std::pair<int, int>>& _SplitSizesDip)
{
	if (!m_pState->pDatabase || !m_pState->pRepositories) { return(false); }
	app::S_DOCUMENT_UI_STATE State;
	State.sDocumentId = m_pState->sDocumentId;
	// 현재 카드가 행을 잃었으면 선택 없음으로 적는다(원본 main_window.py:945~946 은
	// 유효하지 않은 현재 인덱스에 None 을 남긴다).
	const std::optional<std::string>& sCurrent = m_pState->Projection->CurrentCardId();
	if (sCurrent && m_pState->Projection->RowForCard(*sCurrent))
	{
		State.sSelectedCardId = *sCurrent;
	}
	State.nListScrollPosition = m_pState->CardList.ScrollOffsetDip();
	State.eSortMode = m_pState->Projection->SortMode();
	if (m_pState->sDraftId)
	{
		const auto Session = m_pState->pDraftCoordinator->Session(*m_pState->sDraftId);
		if (Session)
		{
			State.sEditorCardId = Session->sCardId;
			State.sEditorBaseRevisionId = Session->sBaseRevisionId;
			State.nEditorCursorQchar = m_pState->cursor_position();
		}
	}
	State.EditorSplitSizes = _SplitSizesDip;
	State.nUpdatedAtUs = now_us();
	app::C_WORKSPACE_STATE_STORE Store(
		*m_pState->pDatabase, *m_pState->pRepositories, m_pState->sWorkspaceId);
	return(Store.SaveDocumentUiState(State) == storage::E_REPO_RESULT::Ok);
}

bool C_DOCUMENT_PAGE::Cleanup()
{
	if (!m_pState || m_pState->bCleaned) { return(true); }
	// 정리 중의 편집 통지(조합 확정 등)가 놓이는 세션에 닿지 않게 먼저 뗀다. 지금까지의
	// 변경은 이미 모두 반영돼 있어 Protect 는 현재 초안을 본다.
	m_pState->Editor.SetContentChangedHandler({});
	// 정리는 거부할 수 없다 - 남은 조합은 창과 함께 버려지고 확정된 본문은 보호한다.
	const std::optional<std::string>& sSurface = m_pState->sDraftId ? m_pState->sDraftId : m_pState->sNewDraftId;
	if (sSurface) { m_pState->pDraftCoordinator->SetImeComposing(*sSurface, false); }
	bool bOk = m_pState->protect_draft_();
	if (m_pState->sDraftId)
	{
		const auto Released = m_pState->pDraftCoordinator->ReleaseSession(*m_pState->sDraftId);
		bOk = bOk && Released.eOutcome == app::E_DRAFT_OUTCOME::Ok;
		m_pState->sDraftId.reset();
	}
	// 카드 없는 글의 NEW 초안 행은 남긴다 - 다음에 문서를 열면 묻지 않고 올린다.
	m_pState->release_new_backing_(false);
	// hListHost 는 페이지가 만들지도 부수지도 않는다(CMain 이 재활용하는 장수 pane 이다) -
	// 서브클래스만 여기서 명시로 걷는다. 최종 Cleanup() 은 소멸자 안에서 도는데, 그 시점에
	// 도 hListHost 는 보통 살아 있다(CMain 소유). WM_NCDESTROY 에 맡기면 페이지 객체가
	// 죽은 뒤에도 pane 의 서브클래스 사슬에 죽은 &State 를 가리키는 항목이 남는다
	// (spec §3.1.5, ratified departure).
	if (::IsWindow(m_pState->hListHost))
	{
		::RemoveWindowSubclass(m_pState->hListHost, &S_STATE::ListHostSubclass, 2);
	}
	if (::IsWindow(m_pState->hEditorHost))
	{
		::RemoveWindowSubclass(m_pState->hEditorHost, &S_STATE::EditorHostSubclass, 4);
	}
	if (m_pState->CardList.IsWindow()) { m_pState->CardList.DestroyWindow(); }
	m_pState->History.Destroy();
	HWND* Windows[] = { &m_pState->hSortCombo, &m_pState->hSourceFilter,
		&m_pState->hTrashButton, &m_pState->hTooltip,
		&m_pState->hStatusLabel, &m_pState->hCancelButton, &m_pState->hSaveButton,
		&m_pState->hFind, &m_pState->hReplace, &m_pState->hEditor };
	for (HWND* pWindow : Windows)
	{
		if (::IsWindow(*pWindow)) { ::DestroyWindow(*pWindow); }
		*pWindow = nullptr;
	}
	if (m_pState->FindBar.IsWindow()) { m_pState->FindBar.DestroyWindow(); }
	// 정리된 페이지가 창에 통지하면 이미 떼어진 자식 HWND 를 다시 읽게 된다.
	m_pState->Notifier = {};
	m_pState->bCleaned = true;
	return(bOk);
}

void C_DOCUMENT_PAGE::SetRecoveryState(S_RECOVERY_STATE* _pState)
{
	m_pState->pRecovery = _pState;
}

std::optional<std::string> C_DOCUMENT_PAGE::EditorCardId() const
{
	return(m_pState->sDraftId ? m_pState->sCurrentCardId : std::nullopt);
}

bool C_DOCUMENT_PAGE::ResumeRecoveryCard(const std::string& _sCardId)
{
	auto& State = *m_pState;
	if (State.bCleaned) { return(false); }
	domain::S_CARD Card;
	if (State.pRepositories->GetCard(_sCardId, &Card) != storage::E_REPO_RESULT::Ok ||
		Card.sDocumentId != State.sDocumentId || Card.nDeletedAtUs) { return(false); }
	// 원본 open_card(app_driven=True): 다른 카드가 열려 있으면 묻지 않고 초안을 보호한 뒤 놓는다.
	if (State.sDraftId && State.sCurrentCardId != _sCardId && !State.detach_session_quietly_()) { return(false); }
	return(this->OpenCard(_sCardId));
}

void C_DOCUMENT_PAGE::SetCleanupObserver(CleanupObserver _Observer)
{
	m_pState->CleanupObserved = std::move(_Observer);
}

bool C_DOCUMENT_PAGE::CleanupEmptyCardBeforeExit()
{
	auto& State = *m_pState;
	// 원본 _cleanup_empty_card(card_editor.py:1233): 연결된 깨끗한 세션이고 조합 중이 아닐 때만.
	if (State.bCleaned || !State.sDraftId || State.composing_()) { return(true); }
	bool bDeleted = false;
	const bool bOk = State.cleanup_empty_card_(State.pDraftCoordinator->Session(*State.sDraftId), bDeleted);
	if (bDeleted)
	{
		// 원본 card_deleted -> _card_deleted(document_page.py:1204): 목록을 다시 읽고 다른 창에 알린다.
		State.refresh_cards();
		State.notify_change();
	}
	return(bOk);
}

void C_DOCUMENT_PAGE::Layout()
{
	if (!m_pState || m_pState->bCleaned) { return; }
	RECT ListClient{};
	RECT EditorClient{};
	::GetClientRect(m_pState->hListHost, &ListClient);
	::GetClientRect(m_pState->hEditorHost, &EditorClient);
	// S5 정렬/필터 위 · 휴지통 아래, 두 행 24 DIP 씩(spec §3.1.3, "DPI-scaled") - 두
	// 번째 반이 홀수 폭의 나머지를 흡수한다(QHBoxLayout 1:1 stretch 와 같다). 96 DPI 에서는
	// 지금과 같은 24 다(fix1 F2 — 감사 parity-2).
	const LONG STRIP_ROW_HEIGHT_DIP = ::MulDiv(24,
		static_cast<int>(::GetDpiForWindow(m_pState->hListHost)), USER_DEFAULT_SCREEN_DPI);
	// 콤보의 창 높이는 열린 드롭다운의 최대 높이를 정한다(spec §3.1.3) - 닫힌 상자는
	// 콤보가 스스로 표준 높이로 줄이므로, 여기서도 생성 때(Init 의 24 + itemCount*20)와
	// 같은 넉넉한 높이를 줘야 목록이 잘리지 않는다. 스트립의 논리 행 높이는 여전히
	// STRIP_ROW_HEIGHT_DIP 다(fix1 F1 — 감사 parity-1: Layout() 이 24 로 다시 누르면
	// Init 의 예방책이 무효화됐었다).
	const LONG SORT_COMBO_HEIGHT_DIP = STRIP_ROW_HEIGHT_DIP + 3 * 20;
	const LONG FILTER_COMBO_HEIGHT_DIP = STRIP_ROW_HEIGHT_DIP + 6 * 20;
	const LONG nHalfWidth = ListClient.right / 2;
	::MoveWindow(m_pState->hSortCombo, 0, 0, nHalfWidth, SORT_COMBO_HEIGHT_DIP, TRUE);
	::MoveWindow(m_pState->hSourceFilter, nHalfWidth, 0,
		ListClient.right - nHalfWidth, FILTER_COMBO_HEIGHT_DIP, TRUE);
	::MoveWindow(m_pState->hTrashButton, 0, STRIP_ROW_HEIGHT_DIP,
		ListClient.right, STRIP_ROW_HEIGHT_DIP, TRUE);
	const LONG nStripHeight = 2 * STRIP_ROW_HEIGHT_DIP;
	// 짧은 fixture 픽스처(예: w4_card_list_test.cpp 의 48 DIP pane)가 스트립 높이와
	// 정확히 같으면 바닥으로 1 DIP 까지 눌린다 - 기존 편집면 한 줄 아래의
	// (std::max)(1L, ...) 관용구와 같다(spec §3.1.3).
	const LONG nListHeight = (std::max)(1L, ListClient.bottom - nStripHeight);
	::MoveWindow(m_pState->CardList.m_hWnd, 0, nStripHeight, ListClient.right, nListHeight, TRUE);
	// 이력 화면은 두 pane 을 합친 자리를 덮는다.
	if (const HWND hHistory = m_pState->History.Hwnd())
	{
		RECT Area{};
		RECT EditorArea{};
		::GetWindowRect(m_pState->hListHost, &Area);
		::GetWindowRect(m_pState->hEditorHost, &EditorArea);
		::UnionRect(&Area, &Area, &EditorArea);
		::MapWindowPoints(nullptr, ::GetParent(hHistory), reinterpret_cast<POINT*>(&Area), 2);
		::SetWindowPos(hHistory, HWND_TOP, Area.left, Area.top,
			Area.right - Area.left, Area.bottom - Area.top, SWP_NOACTIVATE);
	}
	const int nDpi = static_cast<int>(::GetDpiForWindow(m_pState->hEditorHost));
	const auto scaled = [nDpi](int _nDip) { return(::MulDiv(_nDip, nDpi, USER_DEFAULT_SCREEN_DPI)); };
	int nTop = 0;
	if (m_pState->FindBar.IsShown())
	{
		const int nBar = m_pState->FindBar.PreferredHeight();
		::MoveWindow(m_pState->FindBar.m_hWnd, 0, 0, EditorClient.right, nBar, TRUE);
		nTop = nBar + scaled(2);
	}
	// 아래 줄: 상태는 왼쪽, 취소·저장은 오른쪽 끝이다. 단추 폭은 글자에 맞춘다(찾기 막대와 같은 여백).
	const int nFooter = scaled(FOOTER_HEIGHT_DIP);
	const int nFooterTop = (std::max)(0, static_cast<int>(EditorClient.bottom) - nFooter);
	const HFONT hFont = m_pState->FindBar.Font();
	const HDC hDc = ::GetDC(m_pState->hEditorHost);
	const HGDIOBJ hOld = ::SelectObject(hDc, hFont ? hFont : ::GetStockObject(DEFAULT_GUI_FONT));
	const auto button_width = [hDc, &scaled](HWND _hButton)
	{
		wchar_t Text[32]{};
		const int nLength = ::GetWindowTextW(_hButton, Text, ARRAYSIZE(Text));
		SIZE Size{};
		::GetTextExtentPoint32W(hDc, Text, nLength, &Size);
		return(static_cast<int>(Size.cx) + scaled(16));
	};
	const int nSave = button_width(m_pState->hSaveButton);
	const int nCancel = button_width(m_pState->hCancelButton);
	::SelectObject(hDc, hOld);
	::ReleaseDC(m_pState->hEditorHost, hDc);
	const int nSaveLeft = static_cast<int>(EditorClient.right) - nSave;
	const int nCancelLeft = nSaveLeft - scaled(FOOTER_SPACING_DIP) - nCancel;
	for (const HWND hControl : { m_pState->hStatusLabel, m_pState->hCancelButton, m_pState->hSaveButton })
	{
		if (hFont) { ::SendMessageW(hControl, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE); }
	}
	::MoveWindow(m_pState->hStatusLabel, 0, nFooterTop,
		(std::max)(0, nCancelLeft - scaled(FOOTER_SPACING_DIP)), nFooter, TRUE);
	::MoveWindow(m_pState->hCancelButton, nCancelLeft, nFooterTop, nCancel, nFooter, TRUE);
	::MoveWindow(m_pState->hSaveButton, nSaveLeft, nFooterTop, nSave, nFooter, TRUE);
	::MoveWindow(m_pState->hEditor, 0, nTop, EditorClient.right,
		(std::max)(1, nFooterTop - scaled(FOOTER_GAP_DIP) - nTop), TRUE);
}

void C_DOCUMENT_PAGE::SetMultiSelectionEnabled(bool _bEnabled)
{
	m_pState->bMultiSelectionEnabled = _bEnabled;
	if (!m_pState->Projection) { return; }
	// 끌 때의 축소(현재가 선택돼 있으면 현재, 아니면 첫 선택)는 core 규칙이다(W2-0024/0025/0027).
	const bool bCollapses = !_bEnabled && m_pState->Projection->SelectedCardIds().size() > 1;
	m_pState->Projection->SetMultiSelectionEnabled(_bEnabled);
	// 여러 장이 한 장으로 줄면 옛 Shift 기준을 버린다. 0·1장이면 기준을 건드리지 않는다.
	if (bCollapses) { m_pState->CardList.AnchorOnCurrent(); }
	// 행을 잃은 앵커 정리와 다시 그리기를 함께 돈다.
	m_pState->CardList.OnProjectionChanged();
}

bool C_DOCUMENT_PAGE::MultiSelectionEnabled() const
{
	return(m_pState->Projection && m_pState->Projection->MultiSelectionEnabled());
}

bool C_DOCUMENT_PAGE::OnEmptyAreaClicked()
{
	auto& State = *m_pState;
	if (!State.sDraftId)
	{
		// 빈 편집면에서는 닫기 게이트를 돌리지 않는다. 목록 press 가 가져간 포커스만 되돌린다.
		State.focus_editor_now_and_later_();
		return(true);
	}
	// 원본은 거부돼도 편집면 포커스를 확정한다.
	return(this->CloseEditor() != app::E_LEAVE_RESULT::Denied);
}

app::E_LEAVE_RESULT C_DOCUMENT_PAGE::CloseEditor()
{
	const auto Result = this->RequestLeave();
	m_pState->focus_editor_now_and_later_();
	return(Result);
}

void C_DOCUMENT_PAGE::BackToList()
{
	if (pynote::shell::ResolveCardListCommand(this->IsHistoryVisible(), this->HasSession()) ==
		pynote::shell::E_CARD_LIST_COMMAND::RequestLeave)
	{
		this->CloseEditor();
		return;
	}
	this->FocusCardList();
}

void C_DOCUMENT_PAGE::FocusEditor()
{
	m_pState->show_cards_();
	::SetFocus(m_pState->hEditor);
}

bool C_DOCUMENT_PAGE::OpenCard(const std::string& _sCardId)
{
	auto& State = *m_pState;
	if (State.bCleaned) { return(false); }
	domain::S_CARD Card;
	if (State.pRepositories->GetCard(_sCardId, &Card) != storage::E_REPO_RESULT::Ok ||
		Card.sDocumentId != State.sDocumentId) { return(false); }
	// 원본 open_card: show_cards -> reveal_card -> _open_card. 여는 것이 거부돼도 앞의 둘은 남는다.
	State.show_cards_();
	this->RevealCard(_sCardId);
	// 삭제 카드는 State.open_card 가 지금 카드를 닫기 전에 알리고 거절한다.
	return(State.open_card(_sCardId, true));
}

bool C_DOCUMENT_PAGE::DeleteCards(const std::vector<std::string>& _CardIds)
{
	// 원본 뷰는 빈 튜플을 발행하지 않는다.
	if (_CardIds.empty()) { return(false); }
	auto& State = *m_pState;
	// 원본 _can_run_destructive_command -> can_leave_editor(protect_now=True) 다.
	// 카드 세션이 없으면 둘 다 빈 편집면의 NEW 초안을 보호한다.
	if (!this->Protect()) { return(false); }
	if (this->CanLeave() == app::E_LEAVE_RESULT::Denied) { return(false); }
	for (const std::string& sCardId : _CardIds)
	{
		domain::S_CARD Deleted;
		const auto eDeleted = State.pCardService->SoftDelete(sCardId, std::nullopt, false, std::nullopt, &Deleted);
		if (eDeleted != app::E_CARD_SERVICE_RESULT::Ok)
		{
			// 카드별 독립 트랜잭션이라 실패 전까지 지워진 분은 남는다.
			const std::weak_ptr<char> Alive = State.Alive;
			const std::string sDocumentId = State.sDocumentId;
			State.report_failure_(L"카드 삭제 실패", State.card_error_(eDeleted, sCardId));
			// 상자가 도는 동안 페이지가 정리·교체됐으면 건드리지 않는다.
			if (Alive.expired() || State.bCleaned || State.sDocumentId != sDocumentId) { return(false); }
			State.release_if_removed_();
			State.refresh_cards();
			State.notify_change();
			return(false);
		}
	}
	State.release_if_removed_();
	// 원본 refresh() 와 같이 선택·현재가 비워진다 - 다시 선택하지 않는다.
	State.refresh_cards();
	State.notify_change();
	// 원본은 삭제 뒤 포커스를 옮기지 않는다.
	return(true);
}

bool C_DOCUMENT_PAGE::MoveCard(const std::string& _sCardId,
	const std::optional<std::string>& _sBeforeCardId)
{
	// 원본 _move_card(document_page.py:919~932).
	auto& State = *m_pState;
	if (State.bCleaned) { return(false); }
	// 원본 _can_run_destructive_command -> can_leave_editor(protect_now=True) 다.
	if (!this->Protect()) { return(false); }
	if (this->CanLeave() == app::E_LEAVE_RESULT::Denied) { return(false); }
	domain::S_CARD Moved;
	// 낙관적 동시성은 서비스 안에서 트랜잭션과 함께 돈다 - 드래그 시점 리비전을 넘기지
	// 않는다(삭제 경로와 다른 자리다). before == card 도 서비스가 무동작으로 접는다.
	const auto eMoved = State.pCardService->MoveCard(_sCardId, _sBeforeCardId, &Moved);
	if (eMoved != app::E_CARD_SERVICE_RESULT::Ok)
	{
		// 원본처럼 알리고 목록은 다시 읽지 않는다.
		State.report_failure_(L"카드 이동 실패", State.card_error_(eMoved, _sCardId, _sBeforeCardId));
		return(false);
	}
	State.refresh_cards();
	State.notify_change();
	return(true);
}

bool C_DOCUMENT_PAGE::DeleteDraggedCard(const std::string& _sCardId)
{
	// 원본 _delete_dragged_card(document_page.py:978~1036).
	auto& State = *m_pState;
	if (State.bCleaned) { return(false); }
	// 원본 _error_reporter 자리 - 파일 드롭과 같은 알림 통로를 쓴다.
	const auto Report = [&State](const wchar_t* _pszTitle, const std::wstring& _sMessage)
		{
			if (State.DropReporter) { State.DropReporter(State.hEditor, _pszTitle, _sMessage); }
		};
	// 1) 기대 리비전은 드래그 시작 시점의 값이다. 없으면 지우지 않고 끝난다.
	std::optional<std::string> sExpectedRevisionId = State.CardList.ActiveDragRevision(_sCardId);
	if (!sExpectedRevisionId)
	{
		Report(L"카드 삭제 실패", L"드래그 시작 시점의 카드 리비전을 확인할 수 없습니다.");
		return(false);
	}
	// 2) 편집기 세션이 이 카드에 연결돼 있으면 그 초안이 discard 대상이다.
	const bool bConnected =
		State.sDraftId && State.sCurrentCardId && *State.sCurrentCardId == _sCardId;
	const std::optional<std::string> sDiscardDraftId =
		bConnected ? State.sDraftId : std::optional<std::string>{};
	bool bDirty = false;
	if (bConnected)
	{
		const auto Session = State.pDraftCoordinator->Session(*State.sDraftId);
		bDirty = Session && Session->bDirty;
	}
	if (!bConnected)
	{
		// 3) 연결돼 있지 않으면 편집 중인 초안을 먼저 보호한다. 실패하면 지우지 않는다.
		if (!this->Protect())
		{
			Report(L"카드 삭제 중단", L"현재 편집 중인 초안을 보호하지 못해 카드를 삭제하지 않았습니다.");
			return(false);
		}
	}
	else if (bDirty)
	{
		// 4) 연결 + 더티면 3지 선택이다. 연결 + 깨끗하면 프롬프트 없이 바로 지운다.
		E_DRAG_DELETE_CHOICE eChoice = E_DRAG_DELETE_CHOICE::Cancel;
		if (State.DragDelete) { eChoice = State.DragDelete(State.hEditor); }
		else
		{
			// 원본 _ask_drag_delete_choice 와 같은 세 라벨이며 기본 단추는 취소다.
			int nChoice = IDCANCEL;
			{
				// 원본 상자는 ApplicationModal 이다 - 질문 중에는 다른 창도 막는다.
				const C_THREAD_MODAL_GUARD Guard(State.hEditor);
				const C_MESSAGE_BOX_LABELS Labels(L"저장 후 삭제", L"그대로 삭제", L"취소");
				nChoice = ::MessageBoxW(State.hEditor,
					L"저장하지 않은 변경이 있습니다.\n"
					L"변경 내용을 저장한 뒤 삭제하거나 그대로 삭제할 수 있습니다.",
					L"편집 중인 카드 삭제",
					MB_YESNOCANCEL | MB_ICONWARNING | MB_DEFBUTTON3);
			}
			eChoice = nChoice == IDYES ? E_DRAG_DELETE_CHOICE::Save :
				nChoice == IDNO ? E_DRAG_DELETE_CHOICE::Discard : E_DRAG_DELETE_CHOICE::Cancel;
		}
		if (eChoice == E_DRAG_DELETE_CHOICE::Cancel) { return(false); }
		if (eChoice == E_DRAG_DELETE_CHOICE::Save)
		{
			if (!this->Save())
			{
				Report(L"카드 삭제 중단", L"변경 내용을 저장하지 못해 카드를 삭제하지 않았습니다.");
				return(false);
			}
			// 저장 뒤에는 리비전이 올라간다 - 기대 리비전을 다시 읽는다.
			domain::S_CARD Saved;
			if (State.pRepositories->GetCard(_sCardId, &Saved) != storage::E_REPO_RESULT::Ok ||
				Saved.nDeletedAtUs)
			{
				Report(L"카드 삭제 중단", L"저장 뒤 카드 상태를 다시 확인하지 못했습니다.");
				return(false);
			}
			sExpectedRevisionId = Saved.sCurrentRevisionId;
		}
	}
	// 5) soft delete. 초안은 discard 로 넘어가므로 아래 해제 경로가 다시 보호하지 않는다.
	domain::S_CARD Deleted;
	const app::E_CARD_SERVICE_RESULT eDeleted = State.pCardService->SoftDelete(
		_sCardId, sExpectedRevisionId, false, sDiscardDraftId, &Deleted);
	if (eDeleted != app::E_CARD_SERVICE_RESULT::Ok)
	{
		if (eDeleted == app::E_CARD_SERVICE_RESULT::Conflict)
		{
			Report(L"카드 삭제 거부", L"다른 창에서 카드가 변경되어 삭제하지 않았습니다.");
		}
		else { Report(L"카드 삭제 실패", L"카드를 삭제하지 못했습니다."); }
		return(false);
	}
	// 6) 연결돼 있었으면 삭제된 카드의 세션을 놓고 편집면으로 포커스를 옮긴다.
	if (bConnected)
	{
		State.discard_session_for_deleted_card_();
		::SetFocus(State.hEditor);
	}
	State.refresh_cards();
	State.notify_change();
	return(true);
}

bool C_DOCUMENT_PAGE::RevealCard(const std::string& _sCardId)
{
	if (!m_pState || !m_pState->Projection) { return(false); }
	if (m_pState->Revealed) { m_pState->Revealed(_sCardId); }
	// 원본은 index 가 유효하지 않으면 취소 앞에서 돌아간다 - 선택도 대기도 그대로다.
	const auto nRow = m_pState->Projection->RowForCard(_sCardId);
	if (!nRow) { return(false); }
	m_pState->CardList.RevealRow(*nRow);
	return(true);
}

C_DOCUMENT_PAGE::S_VIEW_STATE C_DOCUMENT_PAGE::ViewState() const
{
	S_VIEW_STATE State;
	if (!m_pState || !m_pState->Projection) { return(State); }
	State.sCardId = m_pState->Projection->CurrentCardId();
	State.nScrollOffsetDip = m_pState->CardList.ScrollOffsetDip();
	return(State);
}

void C_DOCUMENT_PAGE::RestoreView(const S_VIEW_STATE& _State)
{
	if (!m_pState || !m_pState->Projection) { return; }
	if (_State.sCardId) { this->RevealCard(*_State.sCardId); }
	// RevealCard 가 스크롤을 옮기므로 위치 복원이 뒤에 온다.
	m_pState->CardList.ScrollToPixel(_State.nScrollOffsetDip);
}

bool C_DOCUMENT_PAGE::RevealCreatedCard(const std::string& _sCardId)
{
	if (!m_pState || !m_pState->Projection || !m_pState->Projection->RowForCard(_sCardId)) { return(false); }
	// 이력 화면에서 가져오기를 했으면 카드 화면으로 돌아와야 보인다. 이력에 있던 포커스는 숨는
	// 창에 남지 않게 옮긴다.
	// CEILING: 원본 Qt 는 카드 화면에서 마지막에 포커스를 가졌던 위젯으로 옮긴다 - 페이지가 그것을
	// 적어 두지 않으므로 늘 편집면이다.
	const HWND hFocus = ::GetFocus();
	const HWND hHistory = m_pState->History.Hwnd();
	const bool bInHistory = hFocus && (hFocus == hHistory || ::IsChild(hHistory, hFocus));
	m_pState->show_cards_();
	if (bInHistory) { ::SetFocus(m_pState->hEditor); }
	return(this->RevealCard(_sCardId));
}

bool C_DOCUMENT_PAGE::OpenSelectedCard()
{
	const std::optional<std::string>& sCurrent = m_pState->Projection->CurrentCardId();
	if (!sCurrent || !m_pState->Projection->RowForCard(*sCurrent)) { return(false); }
	// open_card 가 프로젝션의 현재 카드 문자열을 다시 쓰므로 참조로 넘기지 않는다.
	const std::string sCardId = *sCurrent;
	// 원본 Enter 도 card_open_requested -> reveal_card 를 거쳐 현재 카드 한 장만 남는다.
	return(m_pState->open_card(sCardId, true));
}

bool C_DOCUMENT_PAGE::Save(bool _bInteractive)
{
	m_pState->sFileStatus.clear();
	// 원본 save_current: 카드 세션이 없으면 할 일이 없다 - 글은 NEW 초안에 있다.
	if (!m_pState->sDraftId) { return(true); }
	const auto Result = m_pState->pSaveCoordinator->Save(*m_pState->sDraftId);
	if (Result.eOutcome != app::E_SAVE_OUTCOME::Saved && Result.eOutcome != app::E_SAVE_OUTCOME::Unchanged)
	{
		// 원본 save_conflict -> history.show_save_conflict: 화면은 바꾸지 않고 비교 영역만 채운다.
		if (Result.Conflict) { m_pState->History.ShowSaveConflict(*Result.Conflict); }
		// 원본은 카드 저장 실패만 latch 한다(card_editor.py:137~139).
		m_pState->bCardSaveFailed = true;
		m_pState->refresh_footer_(true);
		return(false);
	}
	m_pState->bCardSaveFailed = false;
	if (Result.Card)
	{
		m_pState->SavedAt = std::make_pair(*m_pState->sDraftId, Result.Card->nUpdatedAtUs);
		m_pState->sSavedFile.clear();
		m_pState->sCurrentCardId = Result.Card->sId;
		m_pState->Projection->UpdateCard(*Result.Card);
		// S5: 저장 경로의 대칭 가드 - false 와 비교한다(spec §3.4.4).
		const bool bWasDirty = m_pState->Projection->IsCardDirty(Result.Card->sId);
		m_pState->Projection->SetCardDirty(Result.Card->sId, false);
		if (bWasDirty) { m_pState->CardList.NotifyCardDirtyChanged(Result.Card->sId); }
	}
	m_pState->refresh_footer_(true);
	// 원본의 저장은 update_card 로 행만 고친다 - 선택·현재가 남는다.
	if (!m_pState->refresh_cards(false)) { return(false); }
	// 원본 save_current: 저장한 카드(바뀐 것이 없어도)의 결속 파일을 맞춘다.
	if (Result.Card) { m_pState->sync_binding_after_save_(*Result.Card, _bInteractive); }
	m_pState->notify_change();
	return(true);
}

void C_DOCUMENT_PAGE::SetCardTrashPrompts(S_CARD_TRASH_PROMPTS _Prompts)
{
	m_pState->TrashPrompts = std::move(_Prompts);
}

// 원본 open_card_trash·_restore_trash_item·_purge_trash_item(document_page.py).
void C_DOCUMENT_PAGE::OpenCardTrash()
{
	auto& State = *m_pState;
	if (State.bCleaned || !State.TrashPrompts.Run) { return; }
	std::vector<domain::S_CARD> Cards;
	if (State.pRepositories->ListCards(State.sDocumentId, &Cards) != storage::E_REPO_RESULT::Ok) { return; }
	std::vector<S_CARD_TRASH_ITEM> Items;
	for (const domain::S_CARD& Card : Cards)
	{
		if (Card.nDeletedAtUs) { Items.push_back({ Card.sId, trash_item_text(Card) }); }
	}

	// 상자가 도는 동안 대화상자가 닫히거나 페이지가 정리·다른 문서로 바뀔 수 있다.
	const std::weak_ptr<char> Alive = State.Alive;
	const std::string sDocumentId = State.sDocumentId;
	const auto current = [&State, Alive, sDocumentId](C_CARD_TRASH_DIALOG& _Dialog)
	{
		if (!_Dialog.Hwnd()) { return(false); }
		if (Alive.expired() || State.bCleaned || State.sDocumentId != sDocumentId)
		{
			_Dialog.Close();
			return(false);
		}
		return(true);
	};
	// 원본 _can_run_destructive_command 다(DeleteCards 와 같은 순서).
	const auto gate = [&State]()
	{
		return(State.pOwner->Protect() && State.pOwner->CanLeave() != app::E_LEAVE_RESULT::Denied);
	};
	const auto report = [&State](HWND _hDialog, const wchar_t* _pszTitle, const std::wstring& _sText)
	{
		if (State.FilePrompts.ReportError) { State.FilePrompts.ReportError(_hDialog, _pszTitle, _sText); }
	};
	const auto succeeded = [&State](C_CARD_TRASH_DIALOG& _Dialog)
	{
		_Dialog.Close();
		State.refresh_cards();
		State.notify_change();
	};

	const auto restore = [&State, current, gate, report, succeeded](
		C_CARD_TRASH_DIALOG& _Dialog, const std::string& _sCardId)
	{
		if (!current(_Dialog) || !gate() || !current(_Dialog)) { return; }
		domain::S_CARD Restored;
		const auto eResult = State.pCardService->RestoreCard(_sCardId, &Restored);
		if (eResult != app::E_CARD_SERVICE_RESULT::Ok)
		{
			std::wstring sError = error_text(State.pDatabase->LastError());
			if (eResult == app::E_CARD_SERVICE_RESULT::NotFound) { sError = L"'" + sError + L"'"; }
			report(_Dialog.Hwnd(), L"카드 복구 실패", sError);
			return;
		}
		succeeded(_Dialog);
	};
	const auto purge = [&State, current, gate, report, succeeded](
		C_CARD_TRASH_DIALOG& _Dialog, const std::string& _sCardId)
	{
		if (!current(_Dialog)) { return; }
		// 확인(기본 '아니요') -> PURGE 입력 -> 이탈 게이트 -> 삭제 순서다.
		if (!State.TrashPrompts.ConfirmDefaultNo || !State.TrashPrompts.ConfirmDefaultNo(_Dialog.Hwnd(),
			L"비가역 완전 삭제", L"이 카드의 리비전과 계보 일부가 물리 삭제됩니다. 계속할까요?") ||
			!current(_Dialog) || !State.TrashPrompts.InputText)
		{
			return;
		}
		const std::optional<std::wstring> sTyped = State.TrashPrompts.InputText(_Dialog.Hwnd(),
			L"완전 삭제 재확인", L"되돌릴 수 없습니다. PURGE를 입력하세요.", std::wstring{});
		if (!sTyped || *sTyped != L"PURGE") { return; }
		if (!current(_Dialog) || !gate() || !current(_Dialog)) { return; }
		const auto Policy = pynote::shell::LoadDataPolicy(*State.pDatabase);
		if (!Policy)
		{
			report(_Dialog.Hwnd(), L"카드 완전 삭제 실패", error_text(State.pDatabase->LastError()));
			return;
		}
		app::C_PURGE_SERVICE Service(*State.pDatabase, *State.pRepositories, &now_us);
		app::S_PURGE_RESULT Result;
		const auto eResult = Service.PurgeCard(_sCardId, Policy->nTrashRetentionDays, &Result);
		if (eResult != app::E_PURGE_RESULT::Ok)
		{
			std::wstring sError = error_text(State.pDatabase->LastError());
			if (eResult == app::E_PURGE_RESULT::NotFound) { sError = L"'" + sError + L"'"; }
			report(_Dialog.Hwnd(), L"카드 완전 삭제 실패", sError);
			return;
		}
		succeeded(_Dialog);
	};

	C_CARD_TRASH_DIALOG Dialog(std::move(Items), restore, purge);
	// 실행기 사본으로 부른다 - 도는 동안 페이지가 사라질 수 있다.
	const CardTrashRunner Run = State.TrashPrompts.Run;
	Run(Dialog, State.hInstance, ::GetAncestor(State.hListHost, GA_ROOT));
}

void C_DOCUMENT_PAGE::SetFilePrompts(S_FILE_PROMPTS _Prompts)
{
	m_pState->FilePrompts = std::move(_Prompts);
}

void C_DOCUMENT_PAGE::SetFileStateNotifier(FileStateNotifier _Notifier)
{
	m_pState->FileStateChanged = std::move(_Notifier);
}

std::wstring C_DOCUMENT_PAGE::BoundFileName() const
{
	if (m_pState->bCleaned) { return(std::wstring{}); }
	const auto Binding = m_pState->connected_binding_();
	return(Binding ? file_name_of(Binding->sPath) : std::wstring{});
}

const std::wstring& C_DOCUMENT_PAGE::FileStatusText() const noexcept { return(m_pState->sFileStatus); }

// 원본 open_file(document_page.py). 이미 결속된 경로의 라우팅은 창(원본 open_file_path)이 먼저 한다.
bool C_DOCUMENT_PAGE::OpenFile(const std::wstring& _sPath)
{
	auto& State = *m_pState;
	if (State.bCleaned) { return(false); }
	const std::wstring sName = std::filesystem::path(_sPath).filename().native();
	const std::string sPath = utf8(_sPath);
	std::vector<std::uint8_t> Bytes;
	std::string sError;
	if (!pynote::platform::ReadFileBounded(sPath, app::MAX_IMPORT_FILE_BYTES + 1, &Bytes, &sError))
	{
		State.report_(L"파일 열기 실패", sName + L": " + error_text(sError));
		return(false);
	}
	if (Bytes.size() > app::MAX_IMPORT_FILE_BYTES)
	{
		State.report_(L"파일 열기 실패", sName + L": 파일당 4 MiB 상한을 초과했습니다.");
		return(false);
	}
	app::S_DETECTED_TEXT Detected;
	if (!app::DetectText(Bytes, &pynote::platform::DecodeSystemAnsiStrict, &Detected))
	{
		return(State.import_rejected_file_(sName, sPath, Bytes));
	}
	// 점유 판정을 이탈 게이트보다 먼저 한다 - 거절될 요청 때문에 지금 편집을 닫지 않는다.
	std::string sResolved;
	std::string sPathKey;
	if (!pynote::platform::ResolveBindingPath(sPath, &sResolved, &sPathKey)) { return(false); }
	app::S_BINDING_PATH_RESOLUTION Resolution;
	if (!app::PrepareBindingPath(*State.pRepositories, sPathKey, &Resolution)) { return(false); }
	if (Resolution.eStatus == app::E_BINDING_PATH_STATUS::HeldByActiveCard)
	{
		State.report_(L"파일 열기 실패", sName + L": 이미 다른 카드에 결속된 파일입니다.");
		return(false);
	}
	if (!State.leave_gate_()) { return(false); }

	if (domain::C_PARAGRAPH_PARSER().IsZeroParagraphInput(Detected.sText))
	{
		// 원본 _start_pending_binding: 열려 있던 카드는 닫고 빈 편집면 + 결속 대기로 연다.
		if (State.sDraftId && this->CloseEditor() == app::E_LEAVE_RESULT::Denied) { return(false); }
		State.Pending = S_STATE::S_PENDING{ { sResolved, Detected.sEncoding, Detected.bBom,
			Detected.eNewline, Detected.bTrailingNewline }, sPathKey };
		this->FocusEditor();
		if (!Bytes.empty()) { State.show_file_status_(L"원본 공백 내용은 첫 저장 때 대체됩니다"); }
		return(true);
	}

	const auto sCardId = State.create_card_from_file_(sName, Detected.sText);
	if (!sCardId) { return(false); }
	// 원본 _binding_for_opened_file. synced_size 는 방금 읽은 바이트 길이다.
	const std::int64_t nNowUs = now_us();
	domain::S_FILE_BINDING Binding;
	Binding.sCardId = *sCardId;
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
	if (State.BindingFiles.Stat(sResolved, &nStatSize, &nStatMtimeNs)) { Binding.nSyncedMtimeNs = nStatMtimeNs; }
	Binding.sSyncedHash = app::HashBytes(Bytes);
	Binding.nSyncedAtUs = nNowUs;
	if (State.pRepositories->UpsertFileBinding(Binding) != storage::E_REPO_RESULT::Ok)
	{
		State.report_(L"파일 열기 실패", sName + L": 파일 결속을 저장하지 못했습니다.");
		return(false);
	}
	if (!this->OpenCard(*sCardId)) { return(false); }
	State.file_state_changed_();
	return(true);
}

// 원본 save_card_as(document_page.py) - 편집 중인 카드를 새 경로에 결속하고 바로 쓴다.
bool C_DOCUMENT_PAGE::SaveAs()
{
	auto& State = *m_pState;
	if (State.bCleaned) { return(false); }
	// 카드가 아직 없는 새 입력이면 먼저 확정해 카드를 만든다.
	if (!State.sDraftId) { this->Save(true); }
	if (!State.sDraftId || !State.sCurrentCardId)
	{
		State.report_(L"다른 이름으로 저장", L"저장할 카드가 없습니다.");
		return(false);
	}
	const std::string sCardId = *State.sCurrentCardId;
	const auto Current = State.binding_of_(sCardId);
	if (!State.FilePrompts.PickSavePath) { return(false); }
	const auto sPicked = State.FilePrompts.PickSavePath(State.hEditor,
		Current ? file_name_of(Current->sPath) : std::wstring{});
	// 상자가 도는 동안 이 카드가 닫혔을 수 있다.
	if (!sPicked || State.bCleaned || State.sCurrentCardId != sCardId) { return(false); }
	std::string sResolved;
	std::string sPathKey;
	if (!pynote::platform::ResolveBindingPath(utf8(*sPicked), &sResolved, &sPathKey)) { return(false); }
	const std::wstring sName = file_name_of(sResolved);
	domain::S_FILE_BINDING Holder;
	const auto eHolder = State.pRepositories->FindActiveBindingByPath(sPathKey, &Holder);
	if (eHolder == storage::E_REPO_RESULT::Ok && Holder.sCardId != sCardId)
	{
		State.report_(L"다른 이름으로 저장 실패", sName + L": 이미 다른 카드에 결속된 파일입니다.");
		return(false);
	}
	if (eHolder != storage::E_REPO_RESULT::Ok && eHolder != storage::E_REPO_RESULT::NotFound) { return(false); }
	app::S_BINDING_PATH_RESOLUTION Resolution;
	if (!app::PrepareBindingPath(*State.pRepositories, sPathKey, &Resolution)) { return(false); }
	// 되쓰기 형식은 지금 결속의 것이고, 없으면 BOM 없는 UTF-8·CRLF 다. 확장자는 강제하지 않는다.
	domain::S_FILE_BINDING Binding;
	Binding.sCardId = sCardId;
	Binding.sPath = sResolved;
	Binding.sPathKey = sPathKey;
	Binding.sEncoding = Current ? Current->sEncoding : std::string("utf-8");
	Binding.bBom = Current && Current->bBom;
	Binding.eNewline = Current ? Current->eNewline : domain::E_NEWLINE_KIND::Crlf;
	Binding.bTrailingNewline = Current && Current->bTrailingNewline;
	Binding.nBoundAtUs = now_us();
	if (State.pRepositories->UpsertFileBinding(Binding) != storage::E_REPO_RESULT::Ok) { return(false); }
	// 결속을 먼저 옮긴 뒤 확정한다 - 편집 중인 본문이 앞 파일이 아니라 새 경로에만 기록된다.
	if (!this->Save(true))
	{
		if (Current) { State.pRepositories->UpsertFileBinding(*Current); }
		else { State.pRepositories->DeleteFileBinding(sCardId); }
		State.file_state_changed_();
		State.report_(L"다른 이름으로 저장 실패", sName + L": 카드를 확정하지 못해 기록하지 않았습니다.");
		return(false);
	}
	domain::S_CARD Card;
	if (State.pRepositories->GetCard(sCardId, &Card) != storage::E_REPO_RESULT::Ok)
	{
		State.report_(L"다른 이름으로 저장 실패", L"카드를 찾지 못했습니다.");
		return(false);
	}
	// 저장 상자가 덮어쓰기를 이미 확인했으므로 외부 변경을 다시 묻지 않는다.
	app::S_FILE_SYNC_RESULT Result;
	State.sync_file_(Card, true, true, &Result);
	if (Result.eOutcome == app::E_FILE_SYNC_OUTCOME::Failed)
	{
		State.file_state_changed_();
		State.report_(L"다른 이름으로 저장 실패", sName + L": " + error_text(Result.sError));
		return(false);
	}
	State.sFileStatus.clear();
	State.file_state_changed_();
	return(true);
}

// 원본 unbind_file - 결속 행만 지운다. 카드와 파일은 건드리지 않는다.
bool C_DOCUMENT_PAGE::UnbindFile()
{
	auto& State = *m_pState;
	if (State.bCleaned) { return(false); }
	if (State.connected_binding_())
	{
		if (State.pRepositories->DeleteFileBinding(*State.sCurrentCardId) != storage::E_REPO_RESULT::Ok) { return(false); }
	}
	else if (!State.Pending) { return(false); }
	State.Pending.reset();
	State.sFileStatus.clear();
	State.file_state_changed_();
	return(true);
}

bool C_DOCUMENT_PAGE::Refresh()
{
	if (!m_pState || m_pState->bCleaned) { return(false); }
	return(m_pState->refresh_cards());
}

void C_DOCUMENT_PAGE::FocusCardList()
{
	m_pState->show_cards_();
	::SetFocus(m_pState->CardList.m_hWnd);
}

void C_DOCUMENT_PAGE::ShowHistory()
{
	auto& State = *m_pState;
	const HWND hHistory = State.History.Hwnd();
	if (!hHistory) { return; }
	// 원본 _selection_changed: 현재 카드가 이력 대상이다(없으면 앞의 대상을 둔다). 이력 화면이 보이는
	// 동안에는 목록이 숨어 현재가 바뀌지 않으므로 보이는 때 한 번 넘긴다.
	if (const auto& sCurrent = State.Projection->CurrentCardId()) { State.History.SetPendingCard(*sCurrent); }
	State.History.Refresh();
	const HWND hFocus = ::GetFocus();
	const bool bWorkspaceFocus = ::IsChild(State.hListHost, hFocus) || ::IsChild(State.hEditorHost, hFocus);
	::ShowWindow(State.hListHost, SW_HIDE);
	::ShowWindow(State.hEditorHost, SW_HIDE);
	::ShowWindow(hHistory, SW_SHOW);
	// 원본 QStackedWidget: 포커스가 가려지는 화면에 있었으면 새 화면으로 옮긴다.
	if (bWorkspaceFocus) { State.History.FocusFirst(); }
}

void C_DOCUMENT_PAGE::ShowFind(bool _bReplace)
{
	// 원본의 Ctrl+F·H 는 편집면의 키 처리라 이력 화면에서는 아무 일도 없다.
	if (this->IsHistoryVisible()) { return; }
	// 막대가 배치 콜백으로 Layout 을 부른 뒤 찾기 입력에 포커스를 둔다(원본 show_find).
	m_pState->FindBar.ShowFind(_bReplace);
}

void C_DOCUMENT_PAGE::ShowNotice(const std::wstring& _sText)
{
	// 조립 문안(sShownStatus)은 건드리지 않는다 - 다음 상태 변화가 이 안내를 덮는다.
	if (m_pState->hStatusLabel) { ::SetWindowTextW(m_pState->hStatusLabel, _sText.c_str()); }
}

void C_DOCUMENT_PAGE::SetDraftNotice(const std::string& _sDraftId, const std::wstring& _sText, bool _bFailed)
{
	auto& State = *m_pState;
	std::optional<S_STATE::S_DRAFT_NOTICE> Notice;
	if (!_sText.empty()) { Notice = S_STATE::S_DRAFT_NOTICE{ _sDraftId, _sText, _bFailed }; }
	// 창은 상태를 맞출 때마다 부른다 - 바뀐 때만 다시 조립한다.
	if (State.DraftNotice == Notice) { return; }
	State.DraftNotice = std::move(Notice);
	State.refresh_footer_();
}

HWND C_DOCUMENT_PAGE::StatusLabelHwnd() const noexcept { return(m_pState->hStatusLabel); }
HWND C_DOCUMENT_PAGE::CancelButtonHwnd() const noexcept { return(m_pState->hCancelButton); }
HWND C_DOCUMENT_PAGE::SaveButtonHwnd() const noexcept { return(m_pState->hSaveButton); }
HWND C_DOCUMENT_PAGE::CardListHwnd() const noexcept { return(m_pState->CardList.m_hWnd); }
C_CARD_LIST& C_DOCUMENT_PAGE::CardList() const noexcept { return(m_pState->CardList); }
C_TEXT_EDITOR& C_DOCUMENT_PAGE::Editor() const noexcept { return(m_pState->Editor); }
C_HISTORY_VIEW& C_DOCUMENT_PAGE::History() const noexcept { return(m_pState->History); }
HWND C_DOCUMENT_PAGE::EditorHwnd() const noexcept { return(m_pState->hEditor); }
HWND C_DOCUMENT_PAGE::FindHwnd() const noexcept { return(m_pState->hFind); }
HWND C_DOCUMENT_PAGE::ReplaceHwnd() const noexcept { return(m_pState->hReplace); }
HWND C_DOCUMENT_PAGE::HistoryHwnd() const noexcept { return(m_pState->History.Hwnd()); }
HWND C_DOCUMENT_PAGE::SortComboHwnd() const noexcept { return(m_pState->hSortCombo); }
HWND C_DOCUMENT_PAGE::SourceFilterHwnd() const noexcept { return(m_pState->hSourceFilter); }
HWND C_DOCUMENT_PAGE::TrashButtonHwnd() const noexcept { return(m_pState->hTrashButton); }
HWND C_DOCUMENT_PAGE::TooltipHwnd() const noexcept { return(m_pState->hTooltip); }

void C_DOCUMENT_PAGE::SetSortMode(domain::E_CARD_LIST_SORT_MODE _eMode)
{
	auto& State = *m_pState;
	// 같은 값이면 core 를 건드리기 전에 여기서 먼저 돌아간다 - core 자체 조기 반환은
	// CancelPendingBrowse()/OnModelReset() 같은 페이지 수준 부작용을 못 막는다
	// (spec §3.1.6).
	if (State.Projection->SortMode() == _eMode) { return; }
	State.CardList.CancelPendingBrowse();
	State.Projection->SetSortMode(_eMode);
	State.CardList.OnModelReset();
}

void C_DOCUMENT_PAGE::SetSourceFilter(std::optional<domain::E_CARD_SOURCE> _eSource)
{
	auto& State = *m_pState;
	// 원본 card_model.py:362~363 의 같은 값 가드 쌍둥이 - 이유는 SetSortMode 와 같다
	// (spec §3.1.7).
	if (State.eSourceFilter == _eSource) { return; }
	State.eSourceFilter = _eSource;
	State.CardList.CancelPendingBrowse();
	// 콤보는 언제나 원소 1개뿐인 집합 또는 빈 필터만 만든다 - UI 경로는 다중 출처를
	// 만들지 않는다(spec §2 의 CAP-FI-057 정정).
	State.Projection->SetSourceFilter(_eSource ?
		std::optional<std::set<domain::E_CARD_SOURCE>>{ std::set<domain::E_CARD_SOURCE>{ *_eSource } } :
		std::nullopt);
	State.CardList.OnModelReset();
}

std::optional<domain::E_CARD_SOURCE> C_DOCUMENT_PAGE::SourceFilter() const noexcept
{
	return(m_pState->eSourceFilter);
}
bool C_DOCUMENT_PAGE::IsHistoryVisible() const noexcept
{
	return(m_pState->History.Hwnd() && ::IsWindowVisible(m_pState->History.Hwnd()));
}
bool C_DOCUMENT_PAGE::HasSession() const noexcept
{
	return(m_pState && m_pState->sDraftId.has_value());
}
bool C_DOCUMENT_PAGE::HasDirtySession() const
{
	if (!m_pState->sDraftId) { return(false); }
	const auto Session = m_pState->pDraftCoordinator->Session(*m_pState->sDraftId);
	return(Session && Session->bDirty);
}
bool C_DOCUMENT_PAGE::HasSaveFailed() const noexcept
{
	return(m_pState && m_pState->bCardSaveFailed);
}
std::optional<std::string> C_DOCUMENT_PAGE::ComposingDraftId() const
{
	if (!m_pState || !m_pState->composing_()) { return(std::nullopt); }
	return(m_pState->sDraftId);
}
