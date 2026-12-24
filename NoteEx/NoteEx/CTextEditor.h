#pragma once

// DirectWrite 편집 컨트롤(W5 S1 [W5-surface]). 본문·선택·undo 는 core C_EDIT_BUFFER 가 소유하고
// 이 클래스는 입력·IME·배치·그리기·접근성을 맡는다. 원본 대조 정본은 editor/card_editor.py 다.

#include <atlbase.h>
#include <atlapp.h>
#include <atlwin.h>

#include <ole2.h>

#include <D2DWrapp/D2DDef.h>
#include <D2DWrapp/D2DSwapTarget.h>
#include <D2DWrapp/D2DText.h>

#include "pynote/core/text/edit_buffer.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace d2d
{
	class C_D2D_DEVICE;
	class C_D2D_BRUSH_CACHE;
}
struct UBreakIterator;
// 끌어 놓기 데이터 판정 결과(CEditorDropTarget.h).
struct S_EDITOR_DROP_DATA;

enum class E_TEXT_INPUT_SOURCE { None, Typing, Paste };

struct S_TEXT_CHANGE
{
	E_TEXT_INPUT_SOURCE eSource{ E_TEXT_INPUT_SOURCE::None };
	std::size_t nAddedChars{ 0 };
};

struct S_IME_SNAPSHOT
{
	std::optional<std::wstring> sResult;
	std::optional<std::wstring> sComposition;
	int nCompositionCursor{ 0 };
};

struct S_TEXT_EDITOR_FRAME
{
	bool bPresented{ false };
	std::size_t nDrawnParagraphs{ 0 };
	bool bCaretDrawn{ false };
	bool bPlaceholderDrawn{ false };
	bool bPreeditDrawn{ false };
	// 선택 글자색으로 문단 배치를 다시 그린 횟수.
	std::size_t nHighlightDraws{ 0 };
	// 끌어 놓기 삽입 위치 표시를 그렸다.
	bool bDropCaretDrawn{ false };
};

using ContentChangedHandler = std::function<void(const S_TEXT_CHANGE&)>;
using ImeReader = std::function<bool(HWND, LPARAM, S_IME_SNAPSHOT*)>;
// 진행 중인 조합에 보내는 요청(CPS_COMPLETE·CPS_CANCEL).
using ImeNotifier = std::function<void(HWND, DWORD)>;
// 찾기·바꾸기 요청(원본 card_editor.py 의 find_requested 류 신호).
enum class E_EDITOR_FIND_COMMAND { Find, Replace, Next, Previous };
using EditorFindHandler = std::function<void(E_EDITOR_FIND_COMMAND)>;
// 우클릭 메뉴를 띄우고 고른 번호를 돌려준다(0 = 취소). 기본값은 비어 있어 시험이 진짜 메뉴를 열지 않는다.
using EditorMenuExecutor = std::function<UINT(HMENU, POINT)>;
enum E_EDITOR_MENU : UINT
{
	EDITOR_MENU_UNDO = 1,
	EDITOR_MENU_REDO,
	EDITOR_MENU_CUT,
	EDITOR_MENU_COPY,
	EDITOR_MENU_PASTE,
	EDITOR_MENU_DELETE,
	EDITOR_MENU_SELECT_ALL,
};
// 원본 files_dropped 신호 - 편집면에 놓인 로컬 파일 경로들이다.
using FilesDroppedHandler = std::function<void(const std::vector<std::wstring>&)>;
// 선택을 끌 때의 실행기(진짜 ::DoDragDrop 은 셸이 건다).
using EditorDragRunner = std::function<HRESULT(IDataObject*, IDropSource*, DWORD, DWORD*)>;

class C_TEXT_EDITOR final : public CWindowImpl<C_TEXT_EDITOR>
{
public:
	DECLARE_WND_CLASS_EX(L"NoteExEditor", CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW, -1)

	C_TEXT_EDITOR();
	~C_TEXT_EDITOR();
	C_TEXT_EDITOR(const C_TEXT_EDITOR&) = delete;
	C_TEXT_EDITOR& operator=(const C_TEXT_EDITOR&) = delete;

	void SetContentChangedHandler(ContentChangedHandler _Handler);
	void SetImeReader(ImeReader _Reader);
	void SetImeNotifier(ImeNotifier _Notifier);
	void AttachRenderServices(d2d::C_D2D_DEVICE* _pDevice, d2d::C_D2D_BRUSH_CACHE* _pBrushCache,
		d2d::C_D2D_TEXT* _pText) noexcept;

	// 알림이 없고 undo 를 비우며 조합을 취소한다.
	void LoadText(const std::wstring& _sText, std::size_t _nCursor);
	std::wstring PlainText() const;
	std::size_t CursorPosition() const noexcept;
	void SetCursorPosition(std::size_t _nPosition);
	// Paste = Block, None/Typing = Mergeable
	bool InsertText(const std::wstring& _sText, E_TEXT_INPUT_SOURCE _eSource);
	bool Undo();
	bool Redo();
	bool Cut();
	bool Copy();
	bool Paste();
	void SelectAll();
	bool IsComposing() const noexcept;
	const std::wstring& Preedit() const noexcept;
	bool Render();

	// ---- 접근성 공급자가 읽는 조회(W5 S6, CTextEditorUia.cpp) ----
	const pynote::core::text::C_EDIT_BUFFER& Buffer() const noexcept { return(m_Buffer); }
	std::size_t NextCluster(std::size_t _nPosition) { return(this->next_cluster_(_nPosition)); }
	std::size_t PreviousCluster(std::size_t _nPosition) { return(this->previous_cluster_(_nPosition)); }
	// 범위 가운데 보이는 부분의 사각형(클라이언트 px). 시각 줄마다 있고 렌더 서비스가 없으면 비어 있다.
	std::vector<RECT> RangeRects(std::size_t _nStart, std::size_t _nEnd);
	// 그 위치의 줄이 첫 줄(_bTop) 또는 마지막 줄이 되게 스크롤한다. 커서는 옮기지 않는다.
	void ScrollToPosition(std::size_t _nPosition, bool _bTop);

	const S_TEXT_EDITOR_FRAME& LastFrame() const noexcept;
	// EndDraw 직전에 부른다 - FLIP_DISCARD 라 present 뒤의 백버퍼는 정의되지 않는다.
	void SetFrameCaptureHook(std::function<void(ID2D1DeviceContext*)> _Hook);
	std::size_t Anchor() const noexcept;
	std::size_t VisualLineCount();
	std::size_t FirstVisibleLine() const noexcept;
	int PageLines() const;
	float LineHeightDip() const;
	// 커서 왼쪽 가장자리·세로 중앙. 배치가 없거나 보이지 않으면 false.
	bool PointFromPosition(std::size_t _nPosition, POINT* _pClientPx);
	std::size_t PositionFromPoint(POINT _ClientPx);
	// ---- 끌어 놓기(W5 S5, 구현은 CEditorDropTarget.cpp) ----
	// 처리기가 없으면 파일 끌기를 거절한다.
	void SetFilesDroppedHandler(FilesDroppedHandler _Handler);
	// 실행기가 없으면 선택을 끌어도 아무것도 하지 않는다.
	void SetDragRunner(EditorDragRunner _Runner);
	IDropTarget* DropTargetForTest() const noexcept;
	std::optional<std::size_t> DropCaret() const noexcept;
	// RegisterDragDrop 등록 보유 여부. 실패는 치명적이지 않다.
	bool HasDropRegistration() const noexcept;

	// 아래는 CTextEditorCommands.cpp 에 있다(S3 [W5-find-view]).
	void SetFindHandler(EditorFindHandler _Handler);
	void SetContextMenuExecutor(EditorMenuExecutor _Executor);
	// 찾으면 선택한다. 끝에 닿으면 반대편에서 다시 찾고, 없으면 커서가 처음(앞)·끝(뒤)에 남는다.
	bool FindText(const std::wstring& _sText, bool _bBackwards, bool _bCaseSensitive);
	bool ReplaceOne(const std::wstring& _sFind, const std::wstring& _sReplacement, bool _bCaseSensitive);
	std::size_t ReplaceAll(const std::wstring& _sFind, const std::wstring& _sReplacement, bool _bCaseSensitive);
	// 선택이 있으면 커서 쪽으로 접고 true.
	bool CollapseSelection();
	// Esc(선택)·F3·Ctrl+F/H·확대/축소 키. 처리했으면 true.
	bool HandleCommandKey(UINT _nKey, bool _bControl, bool _bShift, bool _bAlt);
	// 보기 설정은 본문 통지도 undo 단계도 만들지 않는다. 빈 글꼴 이름과 0 이하 크기는 지금 값을 둔다.
	void SetEditorFont(const std::wstring& _sFamily, int _nPointSize);
	bool SetLineSpacing(double _dMultiplier);
	void Zoom(int _nSteps);
	void ResetZoom();
	void SetWrap(bool _bWrap);
	bool Wrap() const noexcept;
	int FontPointSize() const noexcept;
	const std::wstring& FontFamily() const noexcept;
	float HorizontalOffsetDip() const noexcept;

	BEGIN_MSG_MAP(C_TEXT_EDITOR)
		MESSAGE_HANDLER(WM_CREATE, OnCreate)
		MESSAGE_HANDLER(WM_DESTROY, OnDestroy)
		MESSAGE_HANDLER(WM_PAINT, OnPaint)
		MESSAGE_HANDLER(WM_ERASEBKGND, OnEraseBkgnd)
		MESSAGE_HANDLER(WM_SIZE, OnSize)
		MESSAGE_HANDLER(WM_DPICHANGED_AFTERPARENT, OnDpiChangedAfterParent)
		MESSAGE_HANDLER(WM_SETFOCUS, OnSetFocus)
		MESSAGE_HANDLER(WM_KILLFOCUS, OnKillFocus)
		MESSAGE_HANDLER(WM_SYSCOLORCHANGE, OnPaletteChanged)
		MESSAGE_HANDLER(WM_THEMECHANGED, OnPaletteChanged)
		MESSAGE_HANDLER(WM_SETTINGCHANGE, OnPaletteChanged)
		MESSAGE_HANDLER(WM_GETOBJECT, OnGetObject)
		MESSAGE_HANDLER(WM_TIMER, OnTimer)
		MESSAGE_HANDLER(WM_CHAR, OnChar)
		MESSAGE_HANDLER(WM_KEYDOWN, OnKeyDown)
		MESSAGE_HANDLER(WM_SYSKEYDOWN, OnSysKeyDown)
		MESSAGE_HANDLER(WM_SYSCHAR, OnSysChar)
		MESSAGE_HANDLER(WM_LBUTTONDOWN, OnLButtonDown)
		MESSAGE_HANDLER(WM_LBUTTONDBLCLK, OnLButtonDblClk)
		MESSAGE_HANDLER(WM_MOUSEMOVE, OnMouseMove)
		MESSAGE_HANDLER(WM_LBUTTONUP, OnLButtonUp)
		MESSAGE_HANDLER(WM_CAPTURECHANGED, OnCaptureChanged)
		MESSAGE_HANDLER(WM_SETCURSOR, OnSetCursor)
		MESSAGE_HANDLER(WM_MOUSEWHEEL, OnMouseWheel)
		MESSAGE_HANDLER(WM_VSCROLL, OnVScroll)
		MESSAGE_HANDLER(WM_HSCROLL, OnHScroll)
		MESSAGE_HANDLER(WM_MOUSEHWHEEL, OnMouseHWheel)
		MESSAGE_HANDLER(WM_CONTEXTMENU, OnContextMenu)
		MESSAGE_HANDLER(WM_PASTE, OnPaste)
		MESSAGE_HANDLER(WM_COPY, OnCopy)
		MESSAGE_HANDLER(WM_CUT, OnCut)
		MESSAGE_HANDLER(WM_CLEAR, OnClear)
		MESSAGE_HANDLER(WM_UNDO, OnUndo)
		MESSAGE_HANDLER(WM_GETTEXT, OnGetText)
		MESSAGE_HANDLER(WM_GETTEXTLENGTH, OnGetTextLength)
		MESSAGE_HANDLER(WM_SETTEXT, OnSetText)
		MESSAGE_HANDLER(EM_GETSEL, OnGetSel)
		MESSAGE_HANDLER(EM_SETSEL, OnSetSel)
		MESSAGE_HANDLER(EM_REPLACESEL, OnReplaceSel)
		MESSAGE_HANDLER(EM_CANUNDO, OnCanUndo)
		MESSAGE_HANDLER(WM_GETDLGCODE, OnGetDlgCode)
		MESSAGE_HANDLER(WM_SETFONT, OnIgnoredFont)
		MESSAGE_HANDLER(WM_GETFONT, OnIgnoredFont)
		MESSAGE_HANDLER(WM_IME_SETCONTEXT, OnImeSetContext)
		MESSAGE_HANDLER(WM_IME_REQUEST, OnImeRequest)
		MESSAGE_HANDLER(WM_IME_STARTCOMPOSITION, OnImeStartComposition)
		MESSAGE_HANDLER(WM_IME_COMPOSITION, OnImeComposition)
		MESSAGE_HANDLER(WM_IME_ENDCOMPOSITION, OnImeEndComposition)
	END_MSG_MAP()

private:
	struct S_PARAGRAPH_LAYOUT
	{
		Microsoft::WRL::ComPtr<IDWriteTextLayout> pLayout;
		std::size_t nLines{ 1 };
		bool bMeasured{ false };
		// 가장 긴 줄의 폭(DIP). 줄 바꿈을 끈 화면의 가로 범위다.
		float fWidth{ 0.0f };
	};
	struct S_LINE_POSITION
	{
		std::size_t nParagraph{ 0 };
		std::size_t nLine{ 0 };
	};
	enum class E_DRAG { None, Character, Word, Held };

	LRESULT OnCreate(UINT, WPARAM, LPARAM, BOOL& _bHandled);
	LRESULT OnDestroy(UINT, WPARAM, LPARAM, BOOL& _bHandled);
	LRESULT OnPaint(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnEraseBkgnd(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnSize(UINT, WPARAM, LPARAM _lParam, BOOL&);
	LRESULT OnDpiChangedAfterParent(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnSetFocus(UINT, WPARAM, LPARAM, BOOL& _bHandled);
	LRESULT OnKillFocus(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled);
	LRESULT OnPaletteChanged(UINT, WPARAM, LPARAM, BOOL& _bHandled);
	LRESULT OnGetObject(UINT, WPARAM _wParam, LPARAM _lParam, BOOL& _bHandled);
	LRESULT OnTimer(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled);
	LRESULT OnChar(UINT, WPARAM _wParam, LPARAM, BOOL&);
	LRESULT OnKeyDown(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled);
	LRESULT OnSysKeyDown(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled);
	LRESULT OnSysChar(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled);
	LRESULT OnLButtonDown(UINT, WPARAM _wParam, LPARAM _lParam, BOOL&);
	LRESULT OnLButtonDblClk(UINT, WPARAM, LPARAM _lParam, BOOL&);
	LRESULT OnMouseMove(UINT, WPARAM, LPARAM _lParam, BOOL&);
	LRESULT OnLButtonUp(UINT, WPARAM, LPARAM _lParam, BOOL&);
	LRESULT OnCaptureChanged(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnSetCursor(UINT, WPARAM, LPARAM _lParam, BOOL& _bHandled);
	LRESULT OnMouseWheel(UINT, WPARAM _wParam, LPARAM, BOOL&);
	LRESULT OnVScroll(UINT, WPARAM _wParam, LPARAM, BOOL&);
	LRESULT OnPaste(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnCopy(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnCut(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnClear(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnUndo(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnGetText(UINT, WPARAM _wParam, LPARAM _lParam, BOOL&);
	LRESULT OnGetTextLength(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnSetText(UINT, WPARAM, LPARAM _lParam, BOOL&);
	LRESULT OnGetSel(UINT, WPARAM _wParam, LPARAM _lParam, BOOL&);
	LRESULT OnSetSel(UINT, WPARAM _wParam, LPARAM _lParam, BOOL&);
	LRESULT OnReplaceSel(UINT, WPARAM, LPARAM _lParam, BOOL&);
	LRESULT OnCanUndo(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnGetDlgCode(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnIgnoredFont(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnImeSetContext(UINT, WPARAM _wParam, LPARAM _lParam, BOOL&);
	LRESULT OnImeStartComposition(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnImeComposition(UINT, WPARAM, LPARAM _lParam, BOOL& _bHandled);
	LRESULT OnImeEndComposition(UINT, WPARAM, LPARAM, BOOL& _bHandled);
	LRESULT OnHScroll(UINT, WPARAM _wParam, LPARAM, BOOL&);
	LRESULT OnMouseHWheel(UINT, WPARAM _wParam, LPARAM, BOOL&);
	LRESULT OnContextMenu(UINT, WPARAM, LPARAM _lParam, BOOL& _bHandled);

	void apply_font_(const std::wstring& _sFamily, int _nPointSize);
	void view_changed_(bool _bScrollToCaret);
	float max_scroll_x_() const;
	void set_scroll_x_(float _fX);
	void scroll_x_to_caret_();
	void update_horizontal_bar_();

	// ---- 재변환(WM_IME_REQUEST, W5 S2) ----
	LRESULT OnImeRequest(UINT, WPARAM _wParam, LPARAM _lParam, BOOL& _bHandled);
	LRESULT fill_reconvert_(LPARAM _lParam, bool _bDocumentFeed);
	LRESULT confirm_reconvert_(LPARAM _lParam);
	LRESULT query_char_position_(LPARAM _lParam);
	pynote::core::text::S_TEXT_RANGE reconvert_target_(std::size_t _nFirst, std::size_t _nLast);
	// 조합 글자가 서는 문단 안 자리와, 화면에서 그 자리가 가리는 본문 길이(재변환 중에만 0 이 아니다).
	std::size_t preedit_anchor_(std::size_t _nParagraph) const;
	std::size_t preedit_hidden_() const noexcept;

	// UIA 클라이언트가 듣고 있을 때만 알린다.
	void raise_uia_(int _nEventId);

	bool insert_(std::u16string_view _sText, pynote::core::text::E_EDIT_GROUPING _eGrouping,
		E_TEXT_INPUT_SOURCE _eSource);
	void erase_(pynote::core::text::S_TEXT_RANGE _Range, pynote::core::text::E_EDIT_GROUPING _eGrouping);
	void backspace_();
	void delete_forward_();
	void delete_word_(bool _bForward);
	// 버퍼를 바꾸는 모든 경로의 끝이다. 배치 캐시·스크롤·커서를 맞춘 뒤 핸들러를 정확히 한 번 부른다.
	void apply_change_(const std::vector<pynote::core::text::S_EDIT_DELTA>& _Deltas, E_TEXT_INPUT_SOURCE _eSource,
		bool _bScrollToCaret = true);
	void splice_(const pynote::core::text::S_EDIT_DELTA& _Delta);
	void select_(std::size_t _nAnchor, std::size_t _nCursor, bool _bKeepPreferredX);
	void refresh_view_(bool _bScrollToCaret);
	void after_scroll_();

	bool handle_key_(UINT _nKey, bool _bControl, bool _bShift, bool _bAlt);
	void move_vertical_(long long _nLines, bool _bShift, bool _bPage);
	std::size_t line_edge_(bool _bEnd);
	std::size_t next_cluster_(std::size_t _nPosition);
	std::size_t previous_cluster_(std::size_t _nPosition);
	bool prepare_breaks_(std::size_t _nStart, std::size_t _nLength);

	bool has_services_() const noexcept;
	bool has_area_() const;
	IDWriteTextFormat* format_() const;
	float line_height_() const;
	float client_width_dip_() const;
	float client_height_dip_() const;
	float text_width_dip_() const;
	float px_to_dip_(LONG _nPixels) const noexcept;
	LONG dip_to_px_(float _fDip) const noexcept;
	void resolve_font_();
	void capture_palette_();

	void rebuild_paragraphs_();
	void reset_layouts_() noexcept;
	void invalidate_paragraph_(std::size_t _nParagraph) noexcept;
	void trim_layouts_();
	bool is_preedit_paragraph_(std::size_t _nParagraph) const;
	void forget_preedit_layout_() noexcept;
	void touch_preedit_();
	std::wstring display_text_(std::size_t _nParagraph) const;
	std::size_t display_offset_(std::size_t _nParagraph, std::size_t _nLocal) const;
	std::size_t buffer_offset_(std::size_t _nParagraph, std::size_t _nDisplay) const;
	std::size_t caret_offset_(std::size_t _nParagraph) const;

	Microsoft::WRL::ComPtr<IDWriteTextLayout> build_layout_(std::size_t _nParagraph);
	Microsoft::WRL::ComPtr<IDWriteTextLayout> lay_out_(std::size_t _nParagraph, bool _bKeep);
	void measure_(std::size_t _nParagraph, bool _bKeep);
	Microsoft::WRL::ComPtr<IDWriteTextLayout> layout_for_(std::size_t _nParagraph);
	std::size_t lines_of_(std::size_t _nParagraph);
	void ensure_counts_();
	std::size_t total_lines_() const noexcept;
	std::size_t global_line_(const S_LINE_POSITION& _At) const noexcept;
	void set_top_global_(std::size_t _nLine);
	long long walk_lines_(S_LINE_POSITION* _pAt, long long _nDelta);
	S_LINE_POSITION caret_line_();
	float caret_x_();
	std::size_t position_in_line_(std::size_t _nParagraph, std::size_t _nLine, float _fX);
	void scroll_to_caret_();
	void clamp_top_();
	void scroll_by_(long long _nLines);
	void update_scroll_bar_();
	std::size_t page_step_() const;

	void restart_caret_();
	void place_caret_();
	void position_ime_();
	void complete_composition_();
	void cancel_composition_();

	void drag_to_(POINT _ClientPx);
	void select_by_mouse_(std::size_t _nAnchor, std::size_t _nCursor);
	void auto_scroll_();
	void end_drag_();
	bool point_in_selection_(POINT _ClientPx, std::size_t _nHit);

	void create_drop_target_();
	void destroy_drop_target_();
	DWORD drag_over_(const S_EDITOR_DROP_DATA& _Data, DWORD _nKeyState, POINTL _Screen, DWORD _nAllowed);
	void drag_leave_();
	DWORD drop_(const S_EDITOR_DROP_DATA& _Data, DWORD _nKeyState, POINTL _Screen, DWORD _nAllowed);
	void drop_text_(const std::wstring& _sText, std::size_t _nPosition, bool _bMoveSelection);
	void start_selection_drag_();
	void show_drop_caret_(std::size_t _nPosition);
	int drop_scroll_direction_(POINT _ClientPx) const;
	void drop_scroll_tick_();

	bool ensure_target_();
	void release_target_() noexcept;
	void recover_device_();
	bool render_();
	void draw_(ID2D1DeviceContext* _pDc);
	void draw_selection_(ID2D1DeviceContext* _pDc, IDWriteTextLayout* _pLayout, std::size_t _nParagraph,
		D2D1_POINT_2F _Origin, ID2D1SolidColorBrush* _pHighlight, ID2D1SolidColorBrush* _pHighlightText);

	pynote::core::text::C_EDIT_BUFFER m_Buffer;
	ContentChangedHandler m_Handler;
	ImeReader m_ImeReader;
	ImeNotifier m_ImeNotifier;
	std::wstring m_sPreedit;
	int m_nPreeditCursor{ 0 };
	// 조합 글자가 들어 있는 배치의 문단.
	std::optional<std::size_t> m_nPreeditParagraph;
	wchar_t m_cHighSurrogate{ 0 };
	bool m_bSwallowSysChar{ false };
	bool m_bCancellingIme{ false };
	// 선택이 IME 재변환 대상이다. 조합이 그 선택을 먼저 지우지 않고 확정이 한 번에 바꾼다.
	bool m_bReconverting{ false };
	// 재변환 조합이 END 로 닫혔고 확정이 아직 뒤따를 수 있다.
	bool m_bReconvertEnded{ false };
	// 본문을 바꾸며 버린 재변환의 늦은 조합 메시지를 다음 조합·재변환 요청까지 버린다.
	bool m_bDropLateIme{ false };
	// 마지막으로 IME 에 넘긴 문자열의 본문 위치.
	std::size_t m_nReconvertBase{ 0 };

	d2d::C_D2D_DEVICE* m_pDevice{ nullptr };
	d2d::C_D2D_BRUSH_CACHE* m_pBrushCache{ nullptr };
	d2d::C_D2D_TEXT* m_pText{ nullptr };
	d2d::C_D2D_SWAP_TARGET m_Target;
	// 타깃을 세운 장치. 공유 장치가 바뀌면 여기와 달라진다.
	Microsoft::WRL::ComPtr<ID2D1Device> m_pBuiltDevice;
	Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_pBuiltContext;
	bool m_bRecoveringDevice{ false };
	UINT m_nDpi{ USER_DEFAULT_SCREEN_DPI };
	std::uint32_t m_nBaseColor{ 0 };
	std::uint32_t m_nTextColor{ 0 };
	std::uint32_t m_nHighlightColor{ 0 };
	std::uint32_t m_nHighlightTextColor{ 0 };
	std::uint32_t m_nPlaceholderColor{ 0 };
	std::wstring m_sFontFamily;
	float m_fFontSizeDip{ 0.0f };
	mutable float m_fLineHeightDip{ 0.0f };
	mutable float m_fBaselineDip{ 0.0f };

	std::vector<S_PARAGRAPH_LAYOUT> m_Paragraphs{ 1 };
	std::size_t m_nLayouts{ 0 };
	// 캐시한 배치의 폭(DIP).
	float m_fLayoutWidth{ 0.0f };
	// 면적이 없는 동안 요청된 커서 따라가기.
	bool m_bCaretScrollPending{ false };
	std::size_t m_nTopParagraph{ 0 };
	std::size_t m_nTopLine{ 0 };
	// 위아래 이동이 유지하는 x(DIP). 렌더 서비스가 없으면 UTF-16 열이다.
	std::optional<float> m_PreferredX;

	bool m_bFocused{ false };
	bool m_bCaretOn{ true };

	E_DRAG m_eDrag{ E_DRAG::None };
	bool m_bDragTimer{ false };
	pynote::core::text::S_TEXT_RANGE m_WordAnchor{};
	POINT m_PressPoint{};
	POINT m_LastDragPoint{};
	bool m_bHeldMoved{ false };
	bool m_bDoubleClicked{ false };
	DWORD m_nDoubleClickTime{ 0 };
	POINT m_DoubleClickPoint{};
	int m_nWheelLines{ 0 };
	int m_nWheelPages{ 0 };

	UBreakIterator* m_pBreak{ nullptr };
	std::shared_ptr<std::atomic<C_TEXT_EDITOR*>> m_pUiaLiveness;
	S_TEXT_EDITOR_FRAME m_Frame{};
	std::function<void(ID2D1DeviceContext*)> m_FrameCapture;

	// 보기 설정(S3). 글꼴 이름·크기 DIP 는 위 m_sFontFamily·m_fFontSizeDip 이 갖는다.
	EditorFindHandler m_FindHandler;
	EditorMenuExecutor m_MenuExecutor;
	int m_nFontPointSize{ 11 };
	// Ctrl+0 이 돌아가는 마지막 설정 크기.
	int m_nBasePointSize{ 11 };
	float m_fLineSpacing{ 1.0f };
	bool m_bWrap{ true };
	float m_fScrollX{ 0.0f };
	// 켜져 있는 동안 커서 따라가기가 가로 위치를 두고 간다(마우스로 고르는 중).
	bool m_bHoldScrollX{ false };
	bool m_bHorizontalBar{ false };
	int m_nHWheel{ 0 };

	// ---- 끌어 놓기 ----
	CComPtr<IDropTarget> m_pDropTarget;
	bool m_bDropRegistered{ false };
	FilesDroppedHandler m_FilesDropped;
	EditorDragRunner m_DragRunner;
	std::optional<std::size_t> m_nDropCaret;
	POINT m_DropPoint{};
	bool m_bDropTimer{ false };
};
