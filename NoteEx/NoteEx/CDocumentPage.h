#pragma once

#include <windows.h>
// 드래그 실행기 전달자의 인자 타입(IDataObject·IDropSource)만 필요하다. ATL/WTL·D2DWrapp 을
// 끌어오지 않으므로 W3 시험 TU 의 CreateEvent 순서 계약에 영향이 없다.
#include <ole2.h>

#include "pynote/core/application/window_lifecycle.h"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace pynote::core::application
{
	class C_CARD_SERVICE;
	class C_DRAFT_COORDINATOR;
	class C_FIRST_INPUT_CAPTURE;
	class C_SAVE_COORDINATOR;
	struct S_DOCUMENT_UI_STATE;
	// 복구 질문의 인자·답 타입이다 - 범위 있는 열거형의 불투명 선언은 완전한 타입이다.
	enum class E_DRAFT_DISPOSITION;
	struct S_DRAFT_RECOVERY_CANDIDATE;
}
namespace pynote::core::domain
{
	class C_CARD_LIST_PROJECTION;
	// S5 정렬/출처 필터 진입점의 인자 타입이다 - 같은 패턴(class C_CARD_LIST_PROJECTION;)의
	// 불투명 전방 선언이며 core 도메인 헤더는 여기서 읽지 않는다(W3 CreateEvent 순서 계약).
	enum class E_CARD_LIST_SORT_MODE;
	enum class E_CARD_SOURCE;
}
namespace pynote::core::storage { class C_DATABASE; class C_REPOSITORIES; }
// 카드 목록 컨트롤(CCardList.h). 헤더에서 전역 선언만 하면 ATL/WTL·D2DWrapp 헤더가
// 이 파일을 읽는 모든 TU 로 번지지 않는다(W3 시험 TU 의 CreateEvent 순서 계약 보호).
class C_CARD_LIST;
class C_TEXT_EDITOR;
class C_HISTORY_VIEW;
class C_CARD_TRASH_DIALOG;
struct S_CARD_LIST_DISPLAY;
namespace d2d { class C_D2D_DEVICE; class C_D2D_BRUSH_CACHE; class C_D2D_TEXT; }

// 원본의 id 기본값 str(uuid.uuid4()) 와 같은 모양의 새 식별자다.
std::string NewUuid();

class C_DOCUMENT_PAGE final
{
public:
	enum class E_LEAVE_CHOICE { Save, Discard, Cancel };
	using LeavePrompt = std::function<E_LEAVE_CHOICE(HWND)>;
	// 원본 _ask_drag_delete_choice(document_page.py:1038~1063). LeavePrompt 와 같은 모양의
	// 주입 자리이며 기본값은 진짜 대화상자다(W4 S4 spec §3.3.6).
	enum class E_DRAG_DELETE_CHOICE { Save, Discard, Cancel };
	using DragDeletePrompt = std::function<E_DRAG_DELETE_CHOICE(HWND)>;
	// 카드 생성·저장 완료를 창에 알리는 자리다. 비소유 TU 가 Init 을 부르므로
	// 시그니처를 늘리지 않고 별도 setter 로만 받는다(계약 plan R1 F17).
	using ChangeNotifier = std::function<void()>;
	// 원본 self._error_reporter 자리(파일 드롭 실패: 창, 제목, 본문). 기본값이 없다 - 진짜
	// 대화상자는 셸이 건다(시험 프로세스가 모달을 열지 않게).
	using DropErrorReporter = std::function<void(HWND, const std::wstring&, const std::wstring&)>;
	// 시험 관측 자리: RevealCard 호출(대상 카드)을 행을 옮기기 전에 알린다.
	using RevealObserver = std::function<void(const std::string&)>;
	// 이력 화면의 복구 확인 상자와 복구 실패 알림(창, 제목, 본문). 기본값이 없다 - 셸이 건다.
	using HistoryRestoreConfirm = std::function<bool(HWND, const std::wstring&, const std::wstring&)>;
	using HistoryFailureNotice = std::function<void(HWND, const std::wstring&, const std::wstring&)>;
	// 원본 _ask_recovery_choice 두 곳 - 시작 복구(app.py:1070)와 카드 열기(card_editor.py:1353)는
	// 안내문만 다르다.
	enum class E_RECOVERY_CONTEXT { Startup, OpenCard };
	using RecoveryPrompt = std::function<pynote::core::application::E_DRAFT_DISPOSITION(
		HWND _hOwner, const pynote::core::application::S_DRAFT_RECOVERY_CANDIDATE& _Candidate,
		E_RECOVERY_CONTEXT _eContext)>;
	// 앱 실행 수명의 복구 상태다(원본 WindowManager 의 _recovery_dispositions 와
	// _later_suppressed_card_ids). 모든 창의 페이지가 함께 본다.
	struct S_RECOVERY_STATE
	{
		RecoveryPrompt Prompt;
		// "나중에" 로 고른 카드. 그 카드를 직접 열면 빠진다.
		std::set<std::string> LaterCardIds;
		// 시작 때 정한 처분. 페이지가 자기 문서의 것을 받아 첫 진입에 한 번만 쓴다.
		std::map<std::string, pynote::core::application::E_DRAFT_DISPOSITION> Dispositions;
	};
	// 시험 관측·장애 주입 자리(RevealObserver 와 같은 성격). 빈 카드를 지우기 직전에 부른다.
	using CleanupObserver = std::function<void()>;
	// 원본 card_editor._ask_external_change_choice 의 답이다.
	enum class E_EXTERNAL_CHOICE { Overwrite, Reload, Cancel };
	// 파일 결속의 대화상자 자리다(원본 document_page.py save_card_as·_ask_copy_import,
	// card_editor.py 의 외부 변경 질문). 진짜 대화상자는 셸이 건다. 비면 파일을 덮어쓰지 않고
	// 카드 내용을 유지하는 답이다.
	struct S_FILE_PROMPTS
	{
		// 새 경로를 고른다. 취소는 nullopt 다.
		std::function<std::optional<std::wstring>(HWND, const std::wstring& _sDefaultName)> PickSavePath;
		std::function<E_EXTERNAL_CHOICE(HWND, const std::wstring& _sFileName)> AskExternalChange;
		// 카드를 여는데 파일이 다를 때: 파일에서 다시 읽으면 참이다.
		std::function<bool(HWND, const std::wstring& _sFileName)> AskReloadChanged;
		std::function<bool(HWND, const std::wstring& _sFileName)> AskCopyImport;
		std::function<void(HWND, const std::wstring& _sTitle, const std::wstring& _sText)> ReportError;
	};
	// 창 제목·상태 바가 읽는 결속 상태가 바뀐 자리다.
	using FileStateNotifier = std::function<void()>;
	// 카드 휴지통 대화상자 실행기와 완전 삭제의 두 확인 상자다. 진짜 상자는 셸이 건다. 실행기가
	// 비면 휴지통 단추는 아무 일도 하지 않고, 확인 상자가 비면 거절로 본다.
	using CardTrashRunner = std::function<void(C_CARD_TRASH_DIALOG&, HINSTANCE, HWND _hOwner)>;
	struct S_CARD_TRASH_PROMPTS
	{
		CardTrashRunner Run;
		std::function<bool(HWND, const std::wstring& _sTitle, const std::wstring& _sText)> ConfirmDefaultNo;
		std::function<std::optional<std::wstring>(HWND, const std::wstring& _sTitle,
			const std::wstring& _sLabel, const std::wstring& _sInitial)> InputText;
	};

	C_DOCUMENT_PAGE();
	~C_DOCUMENT_PAGE();
	C_DOCUMENT_PAGE(const C_DOCUMENT_PAGE&) = delete;
	C_DOCUMENT_PAGE& operator=(const C_DOCUMENT_PAGE&) = delete;

	bool Init(
		HINSTANCE _hInstance, HWND _hListHost, HWND _hEditorHost,
		pynote::core::storage::C_DATABASE& _Database,
		pynote::core::storage::C_REPOSITORIES& _Repositories,
		pynote::core::application::C_CARD_SERVICE& _CardService,
		pynote::core::application::C_DRAFT_COORDINATOR& _DraftCoordinator,
		pynote::core::application::C_SAVE_COORDINATOR& _SaveCoordinator,
		std::string _sWorkspaceId, std::string _sDocumentId,
		LeavePrompt _LeavePrompt = {});
	void SetChangeNotifier(ChangeNotifier _Notifier);
	void SetDragDeletePrompt(DragDeletePrompt _Prompt);
	// 진짜 TrackPopupMenu 실행기는 셸이 건다 - 이 자리는 컨트롤로 그대로 넘겨 준다.
	// 페이지 픽스처는 이 함수를 부르지 않으므로 컨트롤 기본값(빈 실행기)이 남는다.
	void SetContextMenuExecutor(std::function<UINT(HMENU, POINT)> _Executor);
	// 진짜 ::DoDragDrop 러너도 같은 이유로 셸이 건다(fix1) - 컨트롤 기본값이 비어 있어야
	// 시험 프로세스가 실제 모달 드래그 루프에 들어가지 않는다. 카드 목록과 편집면에 함께 건다.
	void SetDragRunner(std::function<HRESULT(IDataObject*, IDropSource*, DWORD, DWORD*)> _Runner);
	void SetDropErrorReporter(DropErrorReporter _Reporter);
	void SetRevealObserver(RevealObserver _Observer);
	void SetHistoryBoxes(HistoryRestoreConfirm _Confirm, HistoryFailureNotice _Notice);
	// 최상위 창만 받는 시스템 색·테마 통지를 목록·편집면·이력 화면에 넘긴다.
	void ForwardThemeChange(UINT _uMessage);
	// 아래 둘은 Init 앞에 불러야 첫 프레임부터 그려진다. 서비스가 없으면 목록은
	// 그리지만 않고 행·메시지·Enter·스크롤은 그대로 동작한다.
	void SetRenderServices(d2d::C_D2D_DEVICE* _pDevice,
		d2d::C_D2D_BRUSH_CACHE* _pBrushCache, d2d::C_D2D_TEXT* _pText);
	void SetDisplaySettings(const S_CARD_LIST_DISPLAY& _Display);
	// 편집면 표시 설정(원본 apply_settings): 글꼴 이름(빈 값 = 지금 글꼴), 점 크기, 줄 간격 배수.
	void SetEditorDisplaySettings(const std::wstring& _sFontFamily, int _nFontPointSize, double _dLineSpacing);
	// 원본 card_model.set_preview_line_count - 1 미만은 1 이고, 같은 값이면 목록을 건드리지 않는다.
	void SetPreviewLineCount(std::int64_t _nLines);
	bool PreTranslateMessage(MSG* _pMessage);
	bool Protect();
	// 이탈 승인만(원본 card_editor.can_leave_editor) - 깨끗한 세션은 그대로 둔다. 창 닫기·앱 종료의
	// 영속이 편집기 카드를 기록하려면 승인 뒤에도 세션이 살아 있어야 한다(main_window.py:421~431).
	pynote::core::application::E_LEAVE_RESULT CanLeave();
	// 승인 + 세션 해제 + 편집면 비움 + 목록 포커스(원본 request_close - Back/Esc 경로).
	pynote::core::application::E_LEAVE_RESULT RequestLeave();
	// 원본 request_close(card_editor.py) - 사용자 닫기 조작(Esc·Alt+Left·마우스 뒤로·빈 영역 클릭·
	// 카드 목록 명령)의 자리다. 거부·승인 어느 쪽이든 끝나면 포커스는 편집면이다.
	pynote::core::application::E_LEAVE_RESULT CloseEditor();
	// 원본 _focus_card_list(main_window.py) - back_action 과 card_list_action 의 공통 처분. 이력
	// 화면이거나 연결된 카드가 없으면 목록 포커스, 아니면 편집기 닫기다.
	void BackToList();
	// 원본 focus_editor - 카드 화면으로 돌아가 단일 편집면에 키보드 포커스를 둔다.
	void FocusEditor();
	// 원본 open_card(document_page.py) - 검색 결과 등 바깥 요청의 열기. 이 문서의 살아 있는 카드만 연다.
	bool OpenCard(const std::string& _sCardId);
	bool PersistState(const std::optional<std::pair<int, int>>& _SplitSizesDip);
	bool Cleanup();
	// 기동 복구 상태를 건다(Init 앞). 걸지 않으면 남은 초안이 있는 카드는 편집기에 복원하지 않는다.
	void SetRecoveryState(S_RECOVERY_STATE* _pState);
	// 원본 resume_recovery_card(main_window.py:575) - 앱 주도 열기. 열린 다른 카드는 묻지 않고
	// 초안을 보호한 뒤 놓는다.
	bool ResumeRecoveryCard(const std::string& _sCardId);
	// 지금 편집기에 연결된 카드.
	std::optional<std::string> EditorCardId() const;
	// 원본 cleanup_empty_card_before_exit(card_editor.py:595) - 깨끗한 빈 확정 카드를 휴지통으로
	// 옮긴다. 삭제가 거부되거나 실패하면 false 다.
	bool CleanupEmptyCardBeforeExit();
	void SetCleanupObserver(CleanupObserver _Observer);
	void Layout();

	// 보기 메뉴 토글의 소비자다. 축소 규칙(살아남는 한 장)은 core 프로젝션이 소유한다.
	void SetMultiSelectionEnabled(bool _bEnabled);
	bool MultiSelectionEnabled() const;
	// 원본 _close_editor_on_empty_click(document_page.py:263~275). 마우스 없이도 몰 수 있게 공개다.
	bool OnEmptyAreaClicked();
	// 원본 _delete_cards(document_page.py:795~813) - 파괴적 명령 사전 점검을 거쳐 순서대로 지운다.
	bool DeleteCards(const std::vector<std::string>& _CardIds);
	// 원본 _move_card(document_page.py:919~932) - 낙관적 동시성은 서비스 안에 있고 드래그
	// 시점 리비전을 넘기지 않는다(삭제 경로와 다른 자리다).
	bool MoveCard(const std::string& _sCardId, const std::optional<std::string>& _sBeforeCardId);
	// 원본 _delete_dragged_card(document_page.py:978~1036) - press 시점 리비전으로 CAS 하고
	// 연결된 카드는 초안을 discard 로 넘긴다. DeleteCards 와는 다른 경로다.
	bool DeleteDraggedCard(const std::string& _sCardId);
	// 원본 reveal_card(document_page.py:286~296) - 행을 선택·표시만 하고 편집면에는 연결하지
	// 않는다. 필터에 가려 행이 없으면 false 를 돌리고 선택도 대기 중 휠 탐색도 건드리지 않는다.
	bool RevealCard(const std::string& _sCardId);
	// 원본 view_state/restore_view(document_page.py) - 모델 reset 전의 선택 카드와 세로 스크롤
	// 위치를 적었다가 되돌린다.
	struct S_VIEW_STATE
	{
		std::optional<std::string> sCardId;
		int nScrollOffsetDip{ 0 };
	};
	S_VIEW_STATE ViewState() const;
	void RestoreView(const S_VIEW_STATE& _State);
	// 원본 reveal_created_card - 행이 있으면 카드 화면으로 돌아와 선택·표시한다. 편집 세션은
	// 건드리지 않는다. 필터에 가렸으면 false 이고 아무것도 바꾸지 않는다.
	bool RevealCreatedCard(const std::string& _sCardId);

	bool OpenSelectedCard();
	// _bInteractive 는 사용자의 저장 명령이다 - 그때만 결속 파일의 외부 변경을 묻는다(원본 save_current).
	bool Save(bool _bInteractive = false);
	void SetFilePrompts(S_FILE_PROMPTS _Prompts);
	void SetFileStateNotifier(FileStateNotifier _Notifier);
	void SetCardTrashPrompts(S_CARD_TRASH_PROMPTS _Prompts);
	// 원본 open_card_trash - 이 문서의 삭제 카드를 대화상자에 올리고 복구·완전 삭제를 처리한다.
	void OpenCardTrash();
	// 원본 open_file - 아직 결속되지 않은 파일을 이 문서의 카드 한 장(또는 결속 대기)으로 연다.
	bool OpenFile(const std::wstring& _sPath);
	// 원본 save_card_as·unbind_file.
	bool SaveAs();
	bool UnbindFile();
	// 편집면에 연결된 카드의 결속 파일 이름이다. 결속이 없으면 빈 문자열이다.
	std::wstring BoundFileName() const;
	// 원본 편집기 상태 문구 중 결속 파일에 관한 것. 없으면 빈 문자열이다.
	const std::wstring& FileStatusText() const noexcept;
	// 원본 DocumentPage.refresh() 자리 - 저장소에서 카드 목록을 다시 읽는다.
	bool Refresh();
	void FocusCardList();
	void ShowHistory();
	void ShowFind(bool _bReplace);

	// 원본 CardEditorWorkspace 의 편집면 아래 줄(상태 · 취소 · 저장)이다. 단추는 연결 카드가 있을 때만
	// 켜지고 누르면 창의 IDM_BACK·IDM_SAVE_CARD 와 같은 경로로 간다.
	// 원본 show_notice: 다음 상태 변화까지 상태 자리에 안내를 남긴다.
	void ShowNotice(const std::wstring& _sText);
	// 창이 쥔 초안 통지("초안 보호됨"·"저장 실패")다. 빈 문안이면 걷는다. 그 초안의 세션일 때만 쓴다.
	void SetDraftNotice(const std::string& _sDraftId, const std::wstring& _sText, bool _bFailed);
	HWND StatusLabelHwnd() const noexcept;
	HWND CancelButtonHwnd() const noexcept;
	HWND SaveButtonHwnd() const noexcept;

	HWND CardListHwnd() const noexcept;
	// 컨트롤 자체 API(스크롤 오프셋·프레임 관측)에 닿는 자리다.
	C_CARD_LIST& CardList() const noexcept;
	C_TEXT_EDITOR& Editor() const noexcept;
	C_HISTORY_VIEW& History() const noexcept;
	HWND EditorHwnd() const noexcept;
	HWND FindHwnd() const noexcept;
	HWND ReplaceHwnd() const noexcept;
	HWND HistoryHwnd() const noexcept;
	// S5 정렬/출처 필터/휴지통 스트립과 카드 툴팁 창(spec §3.1.1/§3.2.8, S2/S3 의
	// CardListHwnd() 선례).
	HWND SortComboHwnd() const noexcept;
	HWND SourceFilterHwnd() const noexcept;
	HWND TrashButtonHwnd() const noexcept;
	HWND TooltipHwnd() const noexcept;
	// 원본 card_model.py:338~367 의 두 진입점(sort_combo/source_filter 의
	// currentIndexChanged 가 부르는 자리) - 페이지 자체가 동일값 조기 반환을 먼저 본다
	// (spec §3.1.6~7). core 는 필터의 "현재 선택값" 을 소유하지 않으므로 SourceFilter() 는
	// 페이지 상태의 순수 getter 다.
	void SetSortMode(pynote::core::domain::E_CARD_LIST_SORT_MODE _eMode);
	void SetSourceFilter(std::optional<pynote::core::domain::E_CARD_SOURCE> _eSource);
	std::optional<pynote::core::domain::E_CARD_SOURCE> SourceFilter() const noexcept;
	bool IsHistoryVisible() const noexcept;
	bool HasSession() const noexcept;
	bool HasDirtySession() const;
	// 원본 CardEditor._card_save_failed(:139) 의 latch 다 - 저장 성공까지 남는다.
	bool HasSaveFailed() const noexcept;
	// 조합 중인 연결 초안 ID(원본 protect_now 의 조합 거부가 상태를 세우는 대상). 없으면 nullopt.
	std::optional<std::string> ComposingDraftId() const;
	const std::string& DocumentId() const noexcept { return m_sDocumentId; }

private:
	struct S_STATE;
	std::unique_ptr<S_STATE> m_pState;
	std::string m_sDocumentId;
};
