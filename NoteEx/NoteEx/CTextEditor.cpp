#include "CTextEditor.h"
#include "CEditorDropTarget.h"
#include "CTextEditorUia.h"

#include <uiautomation.h>
#include <windowsx.h>
#include <imm.h>
#include <icu.h>

#include <D2DWrapp/D2DBrushCache.h>
#include <D2DWrapp/D2DDevice.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <utility>

#pragma comment(lib, "D2DWrapp")
#pragma comment(lib, "Imm32")
#pragma comment(lib, "uiautomationcore")
#pragma comment(lib, "icu.lib")

namespace
{
	using pynote::core::text::E_EDIT_GROUPING;
	using pynote::core::text::S_EDIT_DELTA;
	using pynote::core::text::S_TEXT_RANGE;

	constexpr float EDITOR_INSET_DIP = 16.0f;
	constexpr float EDITOR_TAB_STOP_DIP = 80.0f;
	constexpr float EDITOR_FONT_SIZE_DIP = 11.0f * 96.0f / 72.0f;
	// 이 길이까지는 모든 문단을 배치해 줄 수가 정확하다.
	constexpr std::size_t EDITOR_EXACT_COUNT_LIMIT = 65536;
	constexpr std::size_t EDITOR_LAYOUT_CACHE_LIMIT = 256;
	constexpr UINT_PTR EDITOR_CARET_TIMER_ID = 1;
	constexpr UINT_PTR EDITOR_DRAG_TIMER_ID = 2;
	constexpr UINT EDITOR_DRAG_SCROLL_MS = 50;
	constexpr wchar_t EDITOR_PLACEHOLDER[] = L"내용을 입력하면 새 카드가 만들어집니다.";
	// 재변환에 싣는 앞뒤 문맥(UTF-16 단위). 선택·낱말이 이보다 길면 옆 글자만 대상으로 한다.
	constexpr std::size_t EDITOR_RECONVERT_CONTEXT = 1024;

	std::u16string to_u16(std::wstring_view _sText)
	{
		return(std::u16string(_sText.begin(), _sText.end()));
	}

	std::wstring to_wide(std::u16string_view _sText)
	{
		return(std::wstring(_sText.begin(), _sText.end()));
	}

	bool key_down(int _nKey) noexcept
	{
		return(::GetKeyState(_nKey) < 0);
	}

	// 파이썬 str.isprintable() 과 같은 범주 판정이다.
	bool is_printable(char32_t _cPoint) noexcept
	{
		if (_cPoint == U' ') { return(true); }
		switch (::u_charType(static_cast<UChar32>(_cPoint)))
		{
		case U_UNASSIGNED:
		case U_CONTROL_CHAR:
		case U_FORMAT_CHAR:
		case U_SURROGATE:
		case U_PRIVATE_USE_CHAR:
		case U_LINE_SEPARATOR:
		case U_PARAGRAPH_SEPARATOR:
		case U_SPACE_SEPARATOR:
			return(false);
		default:
			return(true);
		}
	}

	bool is_wrap_space(wchar_t _cUnit) noexcept
	{
		return(_cUnit == L' ' || _cUnit == L'\t' || _cUnit == L'\u3000');
	}

	std::uint32_t to_argb(COLORREF _nColor) noexcept
	{
		return(0xFF000000u | (static_cast<std::uint32_t>(GetRValue(_nColor)) << 16)
			| (static_cast<std::uint32_t>(GetGValue(_nColor)) << 8) | static_cast<std::uint32_t>(GetBValue(_nColor)));
	}

	bool read_imm_snapshot(HWND _hWnd, LPARAM _lParam, S_IME_SNAPSHOT* _pOut)
	{
		const HIMC hContext = ::ImmGetContext(_hWnd);
		if (!hContext) { return(false); }
		const auto read = [hContext](DWORD _nIndex)
		{
			std::wstring sText;
			const LONG nBytes = ::ImmGetCompositionStringW(hContext, _nIndex, nullptr, 0);
			if (nBytes > 0)
			{
				sText.resize(static_cast<std::size_t>(nBytes) / sizeof(wchar_t));
				::ImmGetCompositionStringW(hContext, _nIndex, sText.data(), static_cast<DWORD>(nBytes));
			}
			return(sText);
		};
		if (_lParam & GCS_RESULTSTR) { _pOut->sResult = read(GCS_RESULTSTR); }
		if (_lParam & GCS_COMPSTR)
		{
			_pOut->sComposition = read(GCS_COMPSTR);
			_pOut->nCompositionCursor = (_lParam & GCS_CURSORPOS)
				? static_cast<int>(LOWORD(::ImmGetCompositionStringW(hContext, GCS_CURSORPOS, nullptr, 0)))
				: static_cast<int>(_pOut->sComposition->size());
		}
		::ImmReleaseContext(_hWnd, hContext);
		return(true);
	}

	void notify_imm(HWND _hWnd, DWORD _nIndex)
	{
		const HIMC hContext = ::ImmGetContext(_hWnd);
		if (!hContext) { return; }
		::ImmNotifyIME(hContext, NI_COMPOSITIONSTR, _nIndex, 0);
		::ImmReleaseContext(_hWnd, hContext);
	}

	bool open_clipboard(HWND _hWnd) noexcept
	{
		for (int i = 0; i < 5; ++i)
		{
			if (::OpenClipboard(_hWnd) != FALSE) { return(true); }
			::Sleep(10);
		}
		return(false);
	}

	bool write_clipboard(HWND _hWnd, const std::wstring& _sText)
	{
		if (!open_clipboard(_hWnd)) { return(false); }
		bool bWritten = false;
		const SIZE_T nBytes = (_sText.size() + 1) * sizeof(wchar_t);
		HGLOBAL hMemory = ::GlobalAlloc(GMEM_MOVEABLE, nBytes);
		if (hMemory)
		{
			void* pBytes = ::GlobalLock(hMemory);
			if (pBytes)
			{
				std::memcpy(pBytes, _sText.c_str(), nBytes);
				::GlobalUnlock(hMemory);
				bWritten = ::EmptyClipboard() != FALSE && ::SetClipboardData(CF_UNICODETEXT, hMemory) != nullptr;
			}
			// 성공하면 메모리 소유권은 시스템에 있다.
			if (!bWritten) { ::GlobalFree(hMemory); }
		}
		::CloseClipboard();
		return(bWritten);
	}

	bool read_clipboard(HWND _hWnd, std::wstring* _pText)
	{
		if (::IsClipboardFormatAvailable(CF_UNICODETEXT) == FALSE || !open_clipboard(_hWnd)) { return(false); }
		bool bRead = false;
		const HANDLE hData = ::GetClipboardData(CF_UNICODETEXT);
		if (hData)
		{
			const wchar_t* pText = static_cast<const wchar_t*>(::GlobalLock(hData));
			if (pText)
			{
				const std::size_t nUnits = ::GlobalSize(hData) / sizeof(wchar_t);
				_pText->assign(pText, ::wcsnlen(pText, nUnits));
				::GlobalUnlock(hData);
				bRead = true;
			}
		}
		::CloseClipboard();
		return(bRead);
	}

	std::vector<DWRITE_LINE_METRICS> line_metrics(IDWriteTextLayout* _pLayout)
	{
		UINT32 nCount = 0;
		_pLayout->GetLineMetrics(nullptr, 0, &nCount);
		std::vector<DWRITE_LINE_METRICS> Lines(nCount);
		if (nCount == 0 || FAILED(_pLayout->GetLineMetrics(Lines.data(), nCount, &nCount))) { Lines.clear(); }
		return(Lines);
	}

	// 줄 경계의 위치는 다음 줄에 속한다(커서 affinity 없음).
	std::size_t line_of(const std::vector<DWRITE_LINE_METRICS>& _Lines, std::size_t _nOffset,
		std::size_t* _pStart = nullptr)
	{
		std::size_t nLine = 0;
		std::size_t nStart = 0;
		while (nLine + 1 < _Lines.size() && _nOffset >= nStart + _Lines[nLine].length)
		{
			nStart += _Lines[nLine].length;
			++nLine;
		}
		if (_pStart) { *_pStart = nStart; }
		return(nLine);
	}

	// End 와 줄 끝 클릭이 서는 위치. 공백에서 접힌 줄은 그 공백 앞이다.
	std::size_t line_end(const std::vector<DWRITE_LINE_METRICS>& _Lines, std::size_t _nLine, std::size_t _nStart,
		const std::wstring& _sText)
	{
		const DWRITE_LINE_METRICS& Line = _Lines[_nLine];
		std::size_t nEnd = _nStart + Line.length - Line.newlineLength;
		if (_nLine + 1 < _Lines.size() && Line.newlineLength == 0 && nEnd > _nStart && nEnd <= _sText.size()
			&& is_wrap_space(_sText[nEnd - 1]))
		{
			--nEnd;
		}
		return(nEnd);
	}
}

C_TEXT_EDITOR::C_TEXT_EDITOR()
	: m_ImeReader(read_imm_snapshot), m_ImeNotifier(notify_imm)
{
	this->resolve_font_();
}

C_TEXT_EDITOR::~C_TEXT_EDITOR()
{
	// 창이 남은 채 객체가 사라지면 다음 메시지가 죽은 객체로 간다.
	if (this->m_hWnd && this->IsWindow()) { this->DestroyWindow(); }
	if (m_pUiaLiveness) { m_pUiaLiveness->store(nullptr); }
	if (m_pBreak) { ::ubrk_close(m_pBreak); }
}

void C_TEXT_EDITOR::SetContentChangedHandler(ContentChangedHandler _Handler)
{
	m_Handler = std::move(_Handler);
}

void C_TEXT_EDITOR::SetImeReader(ImeReader _Reader)
{
	m_ImeReader = _Reader ? std::move(_Reader) : ImeReader(read_imm_snapshot);
}

void C_TEXT_EDITOR::SetImeNotifier(ImeNotifier _Notifier)
{
	m_ImeNotifier = _Notifier ? std::move(_Notifier) : ImeNotifier(notify_imm);
}

void C_TEXT_EDITOR::AttachRenderServices(d2d::C_D2D_DEVICE* _pDevice, d2d::C_D2D_BRUSH_CACHE* _pBrushCache,
	d2d::C_D2D_TEXT* _pText) noexcept
{
	this->release_target_();
	m_pDevice = _pDevice;
	m_pBrushCache = _pBrushCache;
	m_pText = _pText;
	m_fLineHeightDip = 0.0f;
	this->reset_layouts_();
	if (this->m_hWnd) { this->Invalidate(FALSE); }
}

void C_TEXT_EDITOR::LoadText(const std::wstring& _sText, std::size_t _nCursor)
{
	// 재변환은 조합 글자가 뜨기 전에도, END 뒤 확정이 오기 전에도 걸려 있다.
	const bool bReconverting = m_bReconverting || m_bReconvertEnded;
	const bool bComposing = !m_sPreedit.empty() || bReconverting;
	m_sPreedit.clear();
	m_nPreeditCursor = 0;
	// 취소 중에 재진입하는 IME 메시지는 m_bCancellingIme 가 버린다.
	if (bComposing) { this->cancel_composition_(); }
	// 버린 재변환의 확정이 취소 뒤에 와도 새 본문에 넣지 않는다.
	m_bDropLateIme = m_bDropLateIme || bReconverting;
	m_cHighSurrogate = 0;
	m_Buffer.Load(to_u16(_sText));
	m_Buffer.SetSelection(_nCursor, _nCursor);
	this->rebuild_paragraphs_();
	m_nTopParagraph = 0;
	m_nTopLine = 0;
	m_PreferredX.reset();
	m_bReconverting = false;
	m_bReconvertEnded = false;
	this->refresh_view_(true);
	this->raise_uia_(UIA_Text_TextChangedEventId);
	this->raise_uia_(UIA_Text_TextSelectionChangedEventId);
}

std::wstring C_TEXT_EDITOR::PlainText() const
{
	return(to_wide(m_Buffer.PlainText()));
}

std::size_t C_TEXT_EDITOR::CursorPosition() const noexcept
{
	return(m_Buffer.Cursor());
}

void C_TEXT_EDITOR::SetCursorPosition(std::size_t _nPosition)
{
	this->select_(_nPosition, _nPosition, false);
}

bool C_TEXT_EDITOR::InsertText(const std::wstring& _sText, E_TEXT_INPUT_SOURCE _eSource)
{
	return(this->insert_(to_u16(_sText),
		_eSource == E_TEXT_INPUT_SOURCE::Paste ? E_EDIT_GROUPING::Block : E_EDIT_GROUPING::Mergeable, _eSource));
}

bool C_TEXT_EDITOR::Undo()
{
	std::vector<S_EDIT_DELTA> Deltas;
	if (!m_Buffer.Undo(&Deltas)) { return(false); }
	this->apply_change_(Deltas, E_TEXT_INPUT_SOURCE::None);
	return(true);
}

bool C_TEXT_EDITOR::Redo()
{
	std::vector<S_EDIT_DELTA> Deltas;
	if (!m_Buffer.Redo(&Deltas)) { return(false); }
	this->apply_change_(Deltas, E_TEXT_INPUT_SOURCE::None);
	return(true);
}

bool C_TEXT_EDITOR::Cut()
{
	if (!this->Copy()) { return(false); }
	this->erase_(m_Buffer.Selection(), E_EDIT_GROUPING::Block);
	return(true);
}

bool C_TEXT_EDITOR::Copy()
{
	if (!this->m_hWnd || !m_Buffer.HasSelection()) { return(false); }
	const std::u16string sSelected = m_Buffer.PlainText(m_Buffer.Selection());
	std::wstring sText;
	sText.reserve(sSelected.size());
	for (const char16_t cUnit : sSelected)
	{
		if (cUnit == u'\n') { sText.push_back(L'\r'); }
		sText.push_back(static_cast<wchar_t>(cUnit));
	}
	return(write_clipboard(this->m_hWnd, sText));
}

bool C_TEXT_EDITOR::Paste()
{
	std::wstring sText;
	if (!this->m_hWnd || !read_clipboard(this->m_hWnd, &sText) || sText.empty()) { return(false); }
	return(this->InsertText(sText, E_TEXT_INPUT_SOURCE::Paste));
}

void C_TEXT_EDITOR::SelectAll()
{
	this->select_(0, m_Buffer.Length(), false);
}

bool C_TEXT_EDITOR::IsComposing() const noexcept
{
	return(!m_sPreedit.empty());
}

const std::wstring& C_TEXT_EDITOR::Preedit() const noexcept
{
	return(m_sPreedit);
}

bool C_TEXT_EDITOR::Render()
{
	if (this->m_hWnd) { ::ValidateRect(this->m_hWnd, nullptr); }
	return(this->render_());
}

const S_TEXT_EDITOR_FRAME& C_TEXT_EDITOR::LastFrame() const noexcept
{
	return(m_Frame);
}

void C_TEXT_EDITOR::SetFrameCaptureHook(std::function<void(ID2D1DeviceContext*)> _Hook)
{
	m_FrameCapture = std::move(_Hook);
}

std::size_t C_TEXT_EDITOR::Anchor() const noexcept
{
	return(m_Buffer.Anchor());
}

std::size_t C_TEXT_EDITOR::VisualLineCount()
{
	this->ensure_counts_();
	return(this->total_lines_());
}

std::size_t C_TEXT_EDITOR::FirstVisibleLine() const noexcept
{
	return(this->global_line_(S_LINE_POSITION{ m_nTopParagraph, m_nTopLine }));
}

int C_TEXT_EDITOR::PageLines() const
{
	if (!this->m_hWnd) { return(1); }
	// 위아래 16 DIP 를 뺀 높이에 온전히 들어가는 줄 수다.
	const float fLines = (this->client_height_dip_() - 2.0f * EDITOR_INSET_DIP) / this->line_height_();
	return((std::max)(1, static_cast<int>(std::floor(fLines))));
}

float C_TEXT_EDITOR::LineHeightDip() const
{
	return(this->line_height_());
}

bool C_TEXT_EDITOR::PointFromPosition(std::size_t _nPosition, POINT* _pClientPx)
{
	if (!_pClientPx || !this->has_services_() || !this->m_hWnd) { return(false); }
	const std::size_t nPosition = (std::min)(_nPosition, m_Buffer.Length());
	const std::size_t nParagraph = m_Buffer.ParagraphAt(nPosition);
	if (nParagraph < m_nTopParagraph) { return(false); }
	const auto pLayout = this->layout_for_(nParagraph);
	if (!pLayout) { return(false); }

	const std::size_t nOffset = (nPosition == m_Buffer.Cursor())
		? this->caret_offset_(nParagraph)
		: this->display_offset_(nParagraph, nPosition - m_Buffer.ParagraphStart(nParagraph));
	float fX = 0.0f;
	float fY = 0.0f;
	DWRITE_HIT_TEST_METRICS Metrics{};
	if (FAILED(pLayout->HitTestTextPosition(static_cast<UINT32>(nOffset), FALSE, &fX, &fY, &Metrics))) { return(false); }

	const float fLine = this->line_height_();
	const float fHeight = this->client_height_dip_();
	long long nRow = static_cast<long long>(line_of(line_metrics(pLayout.Get()), nOffset))
		- static_cast<long long>(m_nTopLine);
	for (std::size_t i = m_nTopParagraph; i < nParagraph; ++i)
	{
		nRow += static_cast<long long>(this->lines_of_(i));
		// 아래로 벗어나면 더 배치하지 않는다.
		if (static_cast<float>(nRow) * fLine > fHeight) { return(false); }
	}
	if (nRow < 0) { return(false); }
	const float fMiddle = EDITOR_INSET_DIP + (static_cast<float>(nRow) + 0.5f) * fLine;
	if (fMiddle >= fHeight) { return(false); }
	_pClientPx->x = this->dip_to_px_(EDITOR_INSET_DIP + fX - m_fScrollX);
	_pClientPx->y = this->dip_to_px_(fMiddle);
	return(true);
}

std::size_t C_TEXT_EDITOR::PositionFromPoint(POINT _ClientPx)
{
	const float fX = this->px_to_dip_(_ClientPx.x) - EDITOR_INSET_DIP + m_fScrollX;
	const float fY = this->px_to_dip_(_ClientPx.y) - EDITOR_INSET_DIP;
	// 위 여백과 창 위쪽은 첫 보이는 줄이다.
	const long long nRow = (std::max)(0LL, static_cast<long long>(std::floor(fY / this->line_height_())));
	S_LINE_POSITION At{ m_nTopParagraph, m_nTopLine };
	// 마지막 줄 아래는 문서 끝이다.
	if (this->walk_lines_(&At, nRow) < nRow) { return(m_Buffer.Length()); }
	return(this->position_in_line_(At.nParagraph, At.nLine, fX));
}

LRESULT C_TEXT_EDITOR::OnCreate(UINT, WPARAM, LPARAM, BOOL& _bHandled)
{
	// 같은 객체에 창을 다시 만들 수 있다(정리된 페이지의 재초기화).
	m_Buffer = pynote::core::text::C_EDIT_BUFFER{};
	m_sPreedit.clear();
	m_nPreeditCursor = 0;
	m_cHighSurrogate = 0;
	m_bSwallowSysChar = false;
	m_bCancellingIme = false;
	m_bReconverting = false;
	m_bReconvertEnded = false;
	m_bDropLateIme = false;
	m_nReconvertBase = 0;
	this->rebuild_paragraphs_();
	m_nTopParagraph = 0;
	m_nTopLine = 0;
	m_PreferredX.reset();
	m_bFocused = false;
	m_bCaretOn = true;
	m_bRecoveringDevice = false;
	m_eDrag = E_DRAG::None;
	m_bDoubleClicked = false;
	m_nWheelLines = 0;
	m_nWheelPages = 0;
	m_nHWheel = 0;
	m_fScrollX = 0.0f;
	m_bHorizontalBar = false;
	m_fLayoutWidth = 0.0f;
	m_bCaretScrollPending = false;
	m_Frame = S_TEXT_EDITOR_FRAME{};
	m_nDpi = (std::max<UINT>)(USER_DEFAULT_SCREEN_DPI, ::GetDpiForWindow(this->m_hWnd));
	this->capture_palette_();
	m_fLineHeightDip = 0.0f;
	this->update_scroll_bar_();
	// 끌어 놓기: 정리한 페이지를 다시 열어도 새 창에 다시 건다.
	m_nDropCaret.reset();
	m_bDropTimer = false;
	this->create_drop_target_();
	_bHandled = FALSE;
	return(0);
}

LRESULT C_TEXT_EDITOR::OnDestroy(UINT, WPARAM, LPARAM, BOOL& _bHandled)
{
	// UIA 클라이언트가 창 파괴 뒤에도 들고 있을 수 있는 참조를 무해화한다.
	if (m_pUiaLiveness)
	{
		::UiaReturnRawElementProvider(this->m_hWnd, 0, 0, nullptr);
		m_pUiaLiveness->store(nullptr);
		m_pUiaLiveness.reset();
	}
	::KillTimer(this->m_hWnd, EDITOR_CARET_TIMER_ID);
	::KillTimer(this->m_hWnd, EDITOR_DRAG_TIMER_ID);
	this->destroy_drop_target_();
	if (m_bFocused)
	{
		::DestroyCaret();
		m_bFocused = false;
	}
	m_eDrag = E_DRAG::None;
	m_bDragTimer = false;
	this->release_target_();
	_bHandled = FALSE;
	return(0);
}

LRESULT C_TEXT_EDITOR::OnPaint(UINT, WPARAM, LPARAM, BOOL&)
{
	PAINTSTRUCT Paint{};
	::BeginPaint(this->m_hWnd, &Paint);
	::EndPaint(this->m_hWnd, &Paint);
	// 스왑체인 present 는 BeginPaint 영역과 무관하다. 렌더 서비스가 없으면 그리지 않는다.
	this->render_();
	return(0);
}

LRESULT C_TEXT_EDITOR::OnEraseBkgnd(UINT, WPARAM, LPARAM, BOOL&)
{
	return(1);
}

LRESULT C_TEXT_EDITOR::OnSize(UINT, WPARAM, LPARAM _lParam, BOOL&)
{
	if (m_pBuiltDevice) { m_Target.Resize(LOWORD(_lParam), HIWORD(_lParam)); }
	// 면적이 없는 크기(생성 직후·최소화)에서는 배치와 스크롤 위치를 그대로 둔다.
	if (!this->has_area_()) { return(0); }
	// CEILING: 폭이 바뀌면 작은 문서는 모든 문단을 다시 배치한다.
	const float fWidth = this->text_width_dip_();
	if (fWidth != m_fLayoutWidth)
	{
		m_fLayoutWidth = fWidth;
		this->reset_layouts_();
	}
	if (std::exchange(m_bCaretScrollPending, false)) { this->refresh_view_(true); }
	else { this->after_scroll_(); }
	return(0);
}

LRESULT C_TEXT_EDITOR::OnDpiChangedAfterParent(UINT, WPARAM, LPARAM, BOOL&)
{
	// 자식 창은 WM_DPICHANGED 를 받지 않는다.
	m_nDpi = (std::max<UINT>)(USER_DEFAULT_SCREEN_DPI, ::GetDpiForWindow(this->m_hWnd));
	if (m_pBuiltDevice) { m_Target.SetDpi(static_cast<float>(m_nDpi)); }
	m_fLineHeightDip = 0.0f;
	this->reset_layouts_();
	this->after_scroll_();
	return(0);
}

LRESULT C_TEXT_EDITOR::OnSetFocus(UINT, WPARAM, LPARAM, BOOL& _bHandled)
{
	m_bFocused = true;
	// 그리기는 D2D 가 하고 시스템 커서는 보조 기술이 위치를 찾게만 둔다(ShowCaret 하지 않는다).
	::CreateCaret(this->m_hWnd, nullptr, 1, this->dip_to_px_(this->line_height_()));
	this->place_caret_();
	this->restart_caret_();
	this->Invalidate(FALSE);
	this->raise_uia_(UIA_AutomationFocusChangedEventId);
	_bHandled = FALSE;
	return(0);
}

LRESULT C_TEXT_EDITOR::OnKillFocus(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled)
{
	// 같은 최상위 창 안으로 옮길 때만 확정한다 - 글자가 아직 연결된 카드에 들어간다.
	const HWND hNext = reinterpret_cast<HWND>(_wParam);
	if (this->IsComposing() && hNext
		&& ::GetAncestor(hNext, GA_ROOT) == ::GetAncestor(this->m_hWnd, GA_ROOT))
	{
		this->complete_composition_();
	}
	m_bFocused = false;
	::DestroyCaret();
	::KillTimer(this->m_hWnd, EDITOR_CARET_TIMER_ID);
	this->Invalidate(FALSE);
	_bHandled = FALSE;
	return(0);
}

LRESULT C_TEXT_EDITOR::OnPaletteChanged(UINT, WPARAM, LPARAM, BOOL& _bHandled)
{
	this->capture_palette_();
	this->Invalidate(FALSE);
	_bHandled = FALSE;
	return(0);
}

LRESULT C_TEXT_EDITOR::OnGetObject(UINT, WPARAM _wParam, LPARAM _lParam, BOOL& _bHandled)
{
	if (_lParam != static_cast<LPARAM>(UiaRootObjectId))
	{
		_bHandled = FALSE;
		return(0);
	}
	if (!m_pUiaLiveness) { m_pUiaLiveness = std::make_shared<std::atomic<C_TEXT_EDITOR*>>(this); }
	return(ReturnTextEditorProvider(this->m_hWnd, _wParam, _lParam, m_pUiaLiveness));
}

void C_TEXT_EDITOR::raise_uia_(int _nEventId)
{
	if (!this->m_hWnd || !this->IsWindow() || !::UiaClientsAreListening()) { return; }
	if (!m_pUiaLiveness) { m_pUiaLiveness = std::make_shared<std::atomic<C_TEXT_EDITOR*>>(this); }
	RaiseTextEditorEvent(m_pUiaLiveness, _nEventId);
}

LRESULT C_TEXT_EDITOR::OnTimer(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled)
{
	if (_wParam == EDITOR_CARET_TIMER_ID)
	{
		m_bCaretOn = !m_bCaretOn;
		this->Invalidate(FALSE);
	}
	else if (_wParam == EDITOR_DRAG_TIMER_ID)
	{
		this->auto_scroll_();
	}
	else if (_wParam == EDITOR_DROP_TIMER_ID)
	{
		this->drop_scroll_tick_();
	}
	else
	{
		_bHandled = FALSE;
	}
	return(0);
}

LRESULT C_TEXT_EDITOR::OnChar(UINT, WPARAM _wParam, LPARAM, BOOL&)
{
	const wchar_t cUnit = static_cast<wchar_t>(_wParam);
	const bool bControl = key_down(VK_CONTROL);
	const bool bAlt = key_down(VK_MENU);
	// Ctrl+M/I/Space/H 는 0x0D/0x09/0x20/0x08 을 만든다. Alt 가 함께면 AltGr 입력이라 받는다.
	if (bControl && !bAlt)
	{
		m_cHighSurrogate = 0;
		return(0);
	}
	if (cUnit >= 0xD800 && cUnit <= 0xDBFF)
	{
		m_cHighSurrogate = cUnit;
		return(0);
	}
	const wchar_t cHigh = std::exchange(m_cHighSurrogate, L'\0');
	if (cUnit == 0x08)
	{
		this->backspace_();
		return(0);
	}
	if (cUnit == L'\r')
	{
		this->insert_(key_down(VK_SHIFT) ? u"\u2028" : u"\n", E_EDIT_GROUPING::Mergeable, E_TEXT_INPUT_SOURCE::None);
		return(0);
	}
	if (cUnit == L'\t')
	{
		this->insert_(u"\t", E_EDIT_GROUPING::Mergeable, E_TEXT_INPUT_SOURCE::None);
		return(0);
	}
	if (cUnit < 0x20 || cUnit == 0x7F) { return(0); }

	std::u16string sText;
	char32_t cPoint = cUnit;
	if (cUnit >= 0xDC00 && cUnit <= 0xDFFF)
	{
		if (cHigh == 0) { return(0); }
		sText.push_back(static_cast<char16_t>(cHigh));
		cPoint = 0x10000u + ((static_cast<char32_t>(cHigh) - 0xD800u) << 10) + (static_cast<char32_t>(cUnit) - 0xDC00u);
	}
	sText.push_back(static_cast<char16_t>(cUnit));
	const bool bTyped = is_printable(cPoint) && !bControl && !bAlt && !key_down(VK_LWIN) && !key_down(VK_RWIN);
	this->insert_(sText, E_EDIT_GROUPING::Mergeable,
		bTyped ? E_TEXT_INPUT_SOURCE::Typing : E_TEXT_INPUT_SOURCE::None);
	return(0);
}

LRESULT C_TEXT_EDITOR::OnKeyDown(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled)
{
	// 찾기·확대 키는 자기가 화면을 맞춘다(확대는 커서를 따라가지 않는다).
	if (this->HandleCommandKey(static_cast<UINT>(_wParam), key_down(VK_CONTROL), key_down(VK_SHIFT), key_down(VK_MENU)))
	{
		return(0);
	}
	if (!this->handle_key_(static_cast<UINT>(_wParam), key_down(VK_CONTROL), key_down(VK_SHIFT), key_down(VK_MENU)))
	{
		_bHandled = FALSE;
		return(0);
	}
	// 처리한 키 뒤에는 본문이 안 바뀌어도 커서가 보인다.
	this->refresh_view_(true);
	return(0);
}

LRESULT C_TEXT_EDITOR::OnSysKeyDown(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled)
{
	m_bSwallowSysChar = false;
	if (_wParam != VK_BACK || !key_down(VK_MENU) || key_down(VK_CONTROL))
	{
		_bHandled = FALSE;
		return(0);
	}
	m_bSwallowSysChar = true;
	if (key_down(VK_SHIFT)) { this->Redo(); }
	else { this->Undo(); }
	this->refresh_view_(true);
	return(0);
}

LRESULT C_TEXT_EDITOR::OnSysChar(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled)
{
	if (m_bSwallowSysChar && _wParam == VK_BACK)
	{
		m_bSwallowSysChar = false;
		return(0);
	}
	_bHandled = FALSE;
	return(0);
}

LRESULT C_TEXT_EDITOR::OnLButtonDown(UINT, WPARAM _wParam, LPARAM _lParam, BOOL&)
{
	if (this->IsComposing()) { this->complete_composition_(); }
	if (::GetFocus() != this->m_hWnd) { ::SetFocus(this->m_hWnd); }
	const POINT Point{ GET_X_LPARAM(_lParam), GET_Y_LPARAM(_lParam) };
	const bool bTriple = m_bDoubleClicked
		&& static_cast<DWORD>(::GetMessageTime()) - m_nDoubleClickTime <= ::GetDoubleClickTime()
		&& std::abs(Point.x - m_DoubleClickPoint.x) <= ::GetSystemMetrics(SM_CXDOUBLECLK)
		&& std::abs(Point.y - m_DoubleClickPoint.y) <= ::GetSystemMetrics(SM_CYDOUBLECLK);
	m_bDoubleClicked = false;

	const std::size_t nHit = this->PositionFromPoint(Point);
	if (bTriple)
	{
		const std::size_t nParagraph = m_Buffer.ParagraphAt(nHit);
		const std::size_t nStart = m_Buffer.ParagraphStart(nParagraph);
		const std::size_t nEnd = (std::min)(nStart + m_Buffer.ParagraphLength(nParagraph) + 1, m_Buffer.Length());
		this->select_(nStart, nEnd, false);
		return(0);
	}

	::SetCapture(this->m_hWnd);
	m_PressPoint = Point;
	m_LastDragPoint = Point;
	m_bHeldMoved = false;
	if ((_wParam & MK_SHIFT) != 0 || key_down(VK_SHIFT))
	{
		m_eDrag = E_DRAG::Character;
		this->select_(m_Buffer.Anchor(), nHit, false);
	}
	else if (this->point_in_selection_(Point, nHit))
	{
		// 선택 안을 누르면 뗄 때까지 선택을 둔다.
		m_eDrag = E_DRAG::Held;
	}
	else
	{
		m_eDrag = E_DRAG::Character;
		this->select_(nHit, nHit, false);
	}
	return(0);
}

LRESULT C_TEXT_EDITOR::OnLButtonDblClk(UINT, WPARAM, LPARAM _lParam, BOOL&)
{
	if (this->IsComposing()) { this->complete_composition_(); }
	if (::GetFocus() != this->m_hWnd) { ::SetFocus(this->m_hWnd); }
	const POINT Point{ GET_X_LPARAM(_lParam), GET_Y_LPARAM(_lParam) };
	m_WordAnchor = m_Buffer.WordAt(this->PositionFromPoint(Point));
	m_bDoubleClicked = true;
	m_nDoubleClickTime = static_cast<DWORD>(::GetMessageTime());
	m_DoubleClickPoint = Point;
	::SetCapture(this->m_hWnd);
	m_eDrag = E_DRAG::Word;
	m_LastDragPoint = Point;
	this->select_by_mouse_(m_WordAnchor.nStart, m_WordAnchor.nEnd);
	return(0);
}

LRESULT C_TEXT_EDITOR::OnMouseMove(UINT, WPARAM, LPARAM _lParam, BOOL&)
{
	if (m_eDrag == E_DRAG::None || ::GetCapture() != this->m_hWnd) { return(0); }
	const POINT Point{ GET_X_LPARAM(_lParam), GET_Y_LPARAM(_lParam) };
	if (m_eDrag == E_DRAG::Held)
	{
		// Qt manhattanLength() > startDragDistance - 그 안에서 놓으면 누른 자리로 커서를 옮긴다.
		if (this->px_to_dip_(std::abs(Point.x - m_PressPoint.x) + std::abs(Point.y - m_PressPoint.y))
			> EDITOR_DRAG_START_DIP)
		{
			m_bHeldMoved = true;
			// 선택을 끈다. 뒤에 멤버를 읽지 않는다.
			this->start_selection_drag_();
		}
		return(0);
	}
	m_LastDragPoint = Point;
	this->drag_to_(Point);
	RECT Client{};
	this->GetClientRect(&Client);
	// 줄 바꿈을 끄면 좌우 바깥도 타이머가 밀어 간다(원본 autoScrollTimer 는 화면 밖 어느 쪽이든 돈다).
	const bool bOutside = Point.y < 0 || Point.y >= Client.bottom
		|| (!m_bWrap && (Point.x < 0 || Point.x >= Client.right));
	// 같은 타이머를 다시 걸면 주기가 처음부터 다시 센다 - 움직이는 동안 스크롤이 멎는다.
	if (bOutside && !m_bDragTimer)
	{
		m_bDragTimer = ::SetTimer(this->m_hWnd, EDITOR_DRAG_TIMER_ID, EDITOR_DRAG_SCROLL_MS, nullptr) != 0;
	}
	else if (!bOutside && m_bDragTimer)
	{
		::KillTimer(this->m_hWnd, EDITOR_DRAG_TIMER_ID);
		m_bDragTimer = false;
	}
	return(0);
}

LRESULT C_TEXT_EDITOR::OnLButtonUp(UINT, WPARAM, LPARAM _lParam, BOOL&)
{
	if (m_eDrag == E_DRAG::Held && !m_bHeldMoved)
	{
		const std::size_t nHit = this->PositionFromPoint(POINT{ GET_X_LPARAM(_lParam), GET_Y_LPARAM(_lParam) });
		this->select_by_mouse_(nHit, nHit);
	}
	// 원본 mouseReleaseEvent: 화면 밖으로 끌어 자동 스크롤이 돌던 끌기만 커서를 보이게 한다.
	const bool bAutoScrolled = m_bDragTimer;
	this->end_drag_();
	if (::GetCapture() == this->m_hWnd) { ::ReleaseCapture(); }
	if (bAutoScrolled)
	{
		this->scroll_x_to_caret_();
		this->after_scroll_();
	}
	return(0);
}

LRESULT C_TEXT_EDITOR::OnCaptureChanged(UINT, WPARAM, LPARAM, BOOL&)
{
	this->end_drag_();
	return(0);
}

LRESULT C_TEXT_EDITOR::OnSetCursor(UINT, WPARAM, LPARAM _lParam, BOOL& _bHandled)
{
	if (LOWORD(_lParam) != HTCLIENT)
	{
		_bHandled = FALSE;
		return(0);
	}
	::SetCursor(::LoadCursorW(nullptr, IDC_IBEAM));
	return(TRUE);
}

LRESULT C_TEXT_EDITOR::OnMouseWheel(UINT, WPARAM _wParam, LPARAM, BOOL&)
{
	const int nDelta = GET_WHEEL_DELTA_WPARAM(_wParam);
	UINT nPerNotch = 3;
	::SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &nPerNotch, 0);
	if ((GET_KEYSTATE_WPARAM(_wParam) & (MK_CONTROL | MK_SHIFT)) != 0 || nPerNotch == WHEEL_PAGESCROLL)
	{
		m_nWheelPages += nDelta;
		const int nPages = m_nWheelPages / WHEEL_DELTA;
		m_nWheelPages %= WHEEL_DELTA;
		if (nPages != 0) { this->scroll_by_(-static_cast<long long>(nPages) * this->PageLines()); }
		return(0);
	}
	// 단위는 (줄 x WHEEL_DELTA) 다.
	m_nWheelLines += nDelta * static_cast<int>(nPerNotch);
	const int nLines = m_nWheelLines / WHEEL_DELTA;
	m_nWheelLines %= WHEEL_DELTA;
	if (nLines != 0) { this->scroll_by_(-static_cast<long long>(nLines)); }
	return(0);
}

LRESULT C_TEXT_EDITOR::OnVScroll(UINT, WPARAM _wParam, LPARAM, BOOL&)
{
	switch (LOWORD(_wParam))
	{
	case SB_LINEUP: this->scroll_by_(-1); break;
	case SB_LINEDOWN: this->scroll_by_(1); break;
	case SB_PAGEUP: this->scroll_by_(-static_cast<long long>(this->PageLines())); break;
	case SB_PAGEDOWN: this->scroll_by_(this->PageLines()); break;
	case SB_TOP: this->set_top_global_(0); this->after_scroll_(); break;
	case SB_BOTTOM: this->set_top_global_(this->total_lines_()); this->after_scroll_(); break;
	case SB_THUMBTRACK:
	case SB_THUMBPOSITION:
	{
		SCROLLINFO Info{};
		Info.cbSize = sizeof(Info);
		Info.fMask = SIF_TRACKPOS;
		if (::GetScrollInfo(this->m_hWnd, SB_VERT, &Info) != FALSE)
		{
			this->set_top_global_(static_cast<std::size_t>((std::max)(0, Info.nTrackPos)));
			this->after_scroll_();
		}
		break;
	}
	default: break;
	}
	return(0);
}

LRESULT C_TEXT_EDITOR::OnPaste(UINT, WPARAM, LPARAM, BOOL&)
{
	this->Paste();
	return(0);
}

LRESULT C_TEXT_EDITOR::OnCopy(UINT, WPARAM, LPARAM, BOOL&)
{
	this->Copy();
	return(0);
}

LRESULT C_TEXT_EDITOR::OnCut(UINT, WPARAM, LPARAM, BOOL&)
{
	this->Cut();
	return(0);
}

LRESULT C_TEXT_EDITOR::OnClear(UINT, WPARAM, LPARAM, BOOL&)
{
	this->erase_(m_Buffer.Selection(), E_EDIT_GROUPING::Block);
	return(0);
}

LRESULT C_TEXT_EDITOR::OnUndo(UINT, WPARAM, LPARAM, BOOL&)
{
	return(this->Undo() ? TRUE : FALSE);
}

LRESULT C_TEXT_EDITOR::OnGetText(UINT, WPARAM _wParam, LPARAM _lParam, BOOL&)
{
	const std::size_t nCapacity = static_cast<std::size_t>(_wParam);
	wchar_t* pOut = reinterpret_cast<wchar_t*>(_lParam);
	if (!pOut || nCapacity == 0) { return(0); }
	const std::wstring sText = this->PlainText();
	const std::size_t nCopied = (std::min)(sText.size(), nCapacity - 1);
	std::memcpy(pOut, sText.data(), nCopied * sizeof(wchar_t));
	pOut[nCopied] = L'\0';
	return(static_cast<LRESULT>(nCopied));
}

LRESULT C_TEXT_EDITOR::OnGetTextLength(UINT, WPARAM, LPARAM, BOOL&)
{
	// 평문은 원문과 길이가 같다.
	return(static_cast<LRESULT>(m_Buffer.Length()));
}

LRESULT C_TEXT_EDITOR::OnSetText(UINT, WPARAM, LPARAM _lParam, BOOL&)
{
	const wchar_t* pText = reinterpret_cast<const wchar_t*>(_lParam);
	this->LoadText(pText ? std::wstring(pText) : std::wstring(), 0);
	return(TRUE);
}

LRESULT C_TEXT_EDITOR::OnGetSel(UINT, WPARAM _wParam, LPARAM _lParam, BOOL&)
{
	const S_TEXT_RANGE Range = m_Buffer.Selection();
	if (_wParam) { *reinterpret_cast<DWORD*>(_wParam) = static_cast<DWORD>(Range.nStart); }
	if (_lParam) { *reinterpret_cast<DWORD*>(_lParam) = static_cast<DWORD>(Range.nEnd); }
	if (Range.nStart > 0xFFFF || Range.nEnd > 0xFFFF) { return(-1); }
	return(static_cast<LRESULT>(MAKELONG(Range.nStart, Range.nEnd)));
}

LRESULT C_TEXT_EDITOR::OnSetSel(UINT, WPARAM _wParam, LPARAM _lParam, BOOL&)
{
	const INT_PTR nStart = static_cast<INT_PTR>(_wParam);
	const INT_PTR nEnd = static_cast<INT_PTR>(_lParam);
	if (nStart == -1)
	{
		this->select_(m_Buffer.Cursor(), m_Buffer.Cursor(), false);
		return(0);
	}
	const std::size_t nAnchor = static_cast<std::size_t>((std::max<INT_PTR>)(0, nStart));
	const std::size_t nCursor = (nEnd == -1) ? m_Buffer.Length() : static_cast<std::size_t>((std::max<INT_PTR>)(0, nEnd));
	this->select_(nAnchor, nCursor, false);
	return(0);
}

LRESULT C_TEXT_EDITOR::OnReplaceSel(UINT, WPARAM, LPARAM _lParam, BOOL&)
{
	const wchar_t* pText = reinterpret_cast<const wchar_t*>(_lParam);
	this->insert_(to_u16(pText ? pText : L""), E_EDIT_GROUPING::Block, E_TEXT_INPUT_SOURCE::None);
	return(0);
}

LRESULT C_TEXT_EDITOR::OnCanUndo(UINT, WPARAM, LPARAM, BOOL&)
{
	return(m_Buffer.CanUndo() ? TRUE : FALSE);
}

LRESULT C_TEXT_EDITOR::OnGetDlgCode(UINT, WPARAM, LPARAM, BOOL&)
{
	return(DLGC_WANTALLKEYS | DLGC_WANTARROWS | DLGC_WANTCHARS | DLGC_HASSETSEL);
}

LRESULT C_TEXT_EDITOR::OnIgnoredFont(UINT, WPARAM, LPARAM, BOOL&)
{
	return(0);
}

LRESULT C_TEXT_EDITOR::OnImeSetContext(UINT, WPARAM _wParam, LPARAM _lParam, BOOL&)
{
	// 조합 창은 컨트롤이 직접 그린다.
	return(::DefWindowProcW(this->m_hWnd, WM_IME_SETCONTEXT, _wParam,
		_lParam & ~static_cast<LPARAM>(ISC_SHOWUICOMPOSITIONWINDOW)));
}

LRESULT C_TEXT_EDITOR::OnImeStartComposition(UINT, WPARAM, LPARAM, BOOL&)
{
	m_bReconvertEnded = false;
	m_bDropLateIme = false;
	this->position_ime_();
	return(0);
}

LRESULT C_TEXT_EDITOR::OnImeComposition(UINT, WPARAM, LPARAM _lParam, BOOL& _bHandled)
{
	if (m_bCancellingIme || m_bDropLateIme) { return(0); }
	const bool bResult = (_lParam & GCS_RESULTSTR) != 0;
	const bool bComposition = (_lParam & GCS_COMPSTR) != 0;
	// lParam 0 은 조합 취소다.
	if (_lParam != 0 && !bResult && !bComposition)
	{
		_bHandled = FALSE;
		return(0);
	}
	S_IME_SNAPSHOT Snapshot;
	if (_lParam != 0 && !m_ImeReader(this->m_hWnd, _lParam, &Snapshot)) { return(0); }
	const std::wstring sResult = (bResult && Snapshot.sResult) ? *Snapshot.sResult : std::wstring();
	const std::wstring sComposition = (bComposition && Snapshot.sComposition) ? *Snapshot.sComposition : std::wstring();

	std::vector<S_EDIT_DELTA> Deltas;
	E_TEXT_INPUT_SOURCE eSource = E_TEXT_INPUT_SOURCE::None;
	if (!sResult.empty())
	{
		if ((m_bReconverting || m_bReconvertEnded) && to_u16(sResult) == m_Buffer.PlainText(m_Buffer.Selection()))
		{
			// 재변환을 물린 확정은 원문 그대로다 - 되돌리기 단계와 통지를 만들지 않는다.
			m_Buffer.SetSelection(m_Buffer.Selection().nEnd, m_Buffer.Selection().nEnd);
			this->raise_uia_(UIA_Text_TextSelectionChangedEventId);
		}
		else if (m_Buffer.Insert(to_u16(sResult), E_EDIT_GROUPING::Block, &Deltas)) { eSource = E_TEXT_INPUT_SOURCE::Typing; }
		m_bReconverting = false;
		m_bReconvertEnded = false;
	}
	else if (!sComposition.empty() && m_sPreedit.empty() && m_Buffer.HasSelection() && !m_bReconverting)
	{
		// 선택 위에서 시작하는 조합은 선택 삭제가 자기 단계다.
		m_Buffer.Erase(m_Buffer.Selection(), E_EDIT_GROUPING::Block, &Deltas);
	}
	// 알림 전에 조합 상태를 갱신한다 - 확정+조합 메시지에서 핸들러는 조합 중을 봐야 한다.
	m_sPreedit = sComposition;
	m_nPreeditCursor = (std::clamp)(Snapshot.nCompositionCursor, 0, static_cast<int>(m_sPreedit.size()));
	if (Deltas.empty())
	{
		this->touch_preedit_();
		this->refresh_view_(true);
		return(0);
	}
	this->apply_change_(Deltas, eSource);
	return(0);
}

LRESULT C_TEXT_EDITOR::OnImeEndComposition(UINT, WPARAM, LPARAM, BOOL& _bHandled)
{
	if (!m_sPreedit.empty())
	{
		m_sPreedit.clear();
		m_nPreeditCursor = 0;
		this->touch_preedit_();
		this->refresh_view_(false);
	}
	// IME 가 END 를 확정보다 먼저 보내기도 한다 - 그 확정에도 원문 비교가 필요하다.
	if (m_bReconverting) { m_bReconvertEnded = true; }
	m_bReconverting = false;
	_bHandled = FALSE;
	return(0);
}

// ---- 재변환(한자 변환)과 문맥 공급. 원본은 Qt 6.9.1 입력 컨텍스트가 처리한다 ----
LRESULT C_TEXT_EDITOR::OnImeRequest(UINT, WPARAM _wParam, LPARAM _lParam, BOOL& _bHandled)
{
	switch (_wParam)
	{
	case IMR_RECONVERTSTRING:
		return(this->fill_reconvert_(_lParam, false));
	case IMR_CONFIRMRECONVERTSTRING:
		return(this->confirm_reconvert_(_lParam));
	case IMR_DOCUMENTFEED:
		return(this->fill_reconvert_(_lParam, true));
	case IMR_QUERYCHARPOSITION:
		return(this->query_char_position_(_lParam));
	default:
		_bHandled = FALSE;
		return(0);
	}
}

// 반환 = 필요한 바이트 수, 0 = 줄 것이 없거나 버퍼가 작다. _lParam 0 은 크기만 묻는 호출이다.
LRESULT C_TEXT_EDITOR::fill_reconvert_(LPARAM _lParam, bool _bDocumentFeed)
{
	if (!_bDocumentFeed && this->IsComposing()) { return(0); }
	const std::size_t nCursor = m_Buffer.Cursor();
	const std::size_t nParagraph = m_Buffer.ParagraphAt(nCursor);
	const std::size_t nFirst = m_Buffer.ParagraphStart(nParagraph);
	const std::size_t nLast = nFirst + m_Buffer.ParagraphLength(nParagraph);
	if (nFirst == nLast) { return(0); }
	const S_TEXT_RANGE Target = _bDocumentFeed ? S_TEXT_RANGE{ nCursor, nCursor }
		: this->reconvert_target_(nFirst, nLast);

	// 긴 문단은 앞뒤 문맥만 싣는다. 대리 쌍 가운데서 자르지 않는다.
	const std::u16string_view sRaw = m_Buffer.Raw();
	std::size_t nFrom = Target.nStart - (std::min)(Target.nStart - nFirst, EDITOR_RECONVERT_CONTEXT);
	std::size_t nTo = Target.nEnd + (std::min)(nLast - Target.nEnd, EDITOR_RECONVERT_CONTEXT);
	if (nFrom > nFirst && U16_IS_TRAIL(sRaw[nFrom])) { --nFrom; }
	if (nTo < nLast && U16_IS_TRAIL(sRaw[nTo])) { ++nTo; }
	const std::size_t nUnits = nTo - nFrom;
	const std::size_t nNeeded = sizeof(RECONVERTSTRING) + (nUnits + 1) * sizeof(wchar_t);

	RECONVERTSTRING* pOut = reinterpret_cast<RECONVERTSTRING*>(_lParam);
	if (!pOut) { return(static_cast<LRESULT>(nNeeded)); }
	if (pOut->dwSize < nNeeded) { return(0); }
	pOut->dwVersion = 0;
	pOut->dwStrLen = static_cast<DWORD>(nUnits);
	pOut->dwStrOffset = sizeof(RECONVERTSTRING);
	pOut->dwCompStrLen = static_cast<DWORD>(Target.nEnd - Target.nStart);
	pOut->dwCompStrOffset = static_cast<DWORD>((Target.nStart - nFrom) * sizeof(wchar_t));
	pOut->dwTargetStrLen = pOut->dwCompStrLen;
	pOut->dwTargetStrOffset = pOut->dwCompStrOffset;
	wchar_t* pText = reinterpret_cast<wchar_t*>(pOut + 1);
	std::memcpy(pText, sRaw.data() + nFrom, nUnits * sizeof(wchar_t));
	pText[nUnits] = L'\0';

	// 원본처럼 대상을 선택해 둔다. IME 가 범위를 고치면 CONFIRM 이 다시 고른다.
	if (!_bDocumentFeed && Target.nStart < Target.nEnd)
	{
		m_nReconvertBase = nFrom;
		this->select_(Target.nStart, Target.nEnd, false);
		m_bReconverting = true;
		m_bDropLateIme = false;
	}
	return(static_cast<LRESULT>(nNeeded));
}

// 문단 [_nFirst, _nLast) 안의 재변환 대상. 그 문단 안의 선택이 있으면 그것이고,
// 없으면 원본(reconvertString)과 같은 낱말 규칙이다 - 낱말 머리가 아니면 앞 경계에서 시작한다.
S_TEXT_RANGE C_TEXT_EDITOR::reconvert_target_(std::size_t _nFirst, std::size_t _nLast)
{
	const S_TEXT_RANGE Selection = m_Buffer.Selection();
	if (m_Buffer.HasSelection() && Selection.nStart >= _nFirst && Selection.nEnd <= _nLast
		&& Selection.nEnd - Selection.nStart <= EDITOR_RECONVERT_CONTEXT)
	{
		return(Selection);
	}
	const std::size_t nCursor = m_Buffer.Cursor();
	const int32_t nLocal = static_cast<int32_t>(nCursor - _nFirst);
	int32_t nStart = 0;
	int32_t nEnd = 0;
	UErrorCode eStatus = U_ZERO_ERROR;
	UBreakIterator* pWords = ::ubrk_open(UBRK_WORD, "", reinterpret_cast<const UChar*>(m_Buffer.Raw().data() + _nFirst),
		static_cast<int32_t>(_nLast - _nFirst), &eStatus);
	if (!pWords || U_FAILURE(eStatus)) { return(S_TEXT_RANGE{ nCursor, nCursor }); }
	const bool bWordStart = ::ubrk_isBoundary(pWords, nLocal) && ::ubrk_following(pWords, nLocal) != UBRK_DONE
		&& ::ubrk_getRuleStatus(pWords) >= UBRK_WORD_NONE_LIMIT;
	nStart = (nLocal > 0 && !bWordStart) ? ::ubrk_preceding(pWords, nLocal) : nLocal;
	nEnd = ::ubrk_following(pWords, nStart);
	::ubrk_close(pWords);
	if (nEnd == UBRK_DONE) { nEnd = nStart; }
	const S_TEXT_RANGE Word{ _nFirst + static_cast<std::size_t>(nStart), _nFirst + static_cast<std::size_t>(nEnd) };
	if (Word.nEnd - Word.nStart <= EDITOR_RECONVERT_CONTEXT) { return(Word); }
	return(nCursor > _nFirst ? S_TEXT_RANGE{ this->previous_cluster_(nCursor), nCursor }
		: S_TEXT_RANGE{ nCursor, this->next_cluster_(nCursor) });
}

// IME 가 고친 범위를 받아들여 선택한다. 넘긴 문자열과 맞지 않으면 거절한다.
LRESULT C_TEXT_EDITOR::confirm_reconvert_(LPARAM _lParam)
{
	const RECONVERTSTRING* pIn = reinterpret_cast<const RECONVERTSTRING*>(_lParam);
	if (!pIn || this->IsComposing() || pIn->dwStrOffset > pIn->dwSize
		|| pIn->dwStrLen > (pIn->dwSize - pIn->dwStrOffset) / sizeof(wchar_t))
	{
		return(FALSE);
	}
	const std::size_t nOffset = pIn->dwCompStrOffset / sizeof(wchar_t);
	if (pIn->dwCompStrLen == 0 || nOffset > pIn->dwStrLen || pIn->dwCompStrLen > pIn->dwStrLen - nOffset)
	{
		return(FALSE);
	}
	const std::u16string_view sGiven(
		reinterpret_cast<const char16_t*>(reinterpret_cast<const BYTE*>(pIn) + pIn->dwStrOffset), pIn->dwStrLen);
	const std::u16string_view sRaw = m_Buffer.Raw();
	if (m_nReconvertBase > sRaw.size() || sRaw.substr(m_nReconvertBase, pIn->dwStrLen) != sGiven) { return(FALSE); }
	std::size_t nStart = m_nReconvertBase + nOffset;
	std::size_t nEnd = nStart + pIn->dwCompStrLen;
	// 대리 쌍은 통째로 바꾼다.
	if (nStart > 0 && U16_IS_TRAIL(sRaw[nStart])) { --nStart; }
	if (nEnd < sRaw.size() && U16_IS_TRAIL(sRaw[nEnd])) { ++nEnd; }
	this->select_(nStart, nEnd, false);
	m_bReconverting = true;
	return(TRUE);
}

// 조합 시작에서 dwCharPos 만큼 간 글자의 화면 좌표. 조합이 없으면 커서다.
LRESULT C_TEXT_EDITOR::query_char_position_(LPARAM _lParam)
{
	IMECHARPOSITION* pOut = reinterpret_cast<IMECHARPOSITION*>(_lParam);
	if (!pOut || pOut->dwSize < sizeof(IMECHARPOSITION)) { return(0); }
	POINT Caret{};
	if (!this->PointFromPosition(m_Buffer.Cursor(), &Caret)) { return(0); }
	const std::size_t nParagraph = m_Buffer.ParagraphAt(m_Buffer.Cursor());
	const auto pLayout = this->layout_for_(nParagraph);
	if (!pLayout) { return(0); }
	const std::size_t nCaret = this->caret_offset_(nParagraph);
	const std::size_t nAt = this->IsComposing()
		? this->preedit_anchor_(nParagraph) + (std::min<std::size_t>)(pOut->dwCharPos, m_sPreedit.size())
		: nCaret;
	float fCaretX = 0.0f;
	float fCaretY = 0.0f;
	float fX = 0.0f;
	float fY = 0.0f;
	DWRITE_HIT_TEST_METRICS Metrics{};
	if (FAILED(pLayout->HitTestTextPosition(static_cast<UINT32>(nCaret), FALSE, &fCaretX, &fCaretY, &Metrics))
		|| FAILED(pLayout->HitTestTextPosition(static_cast<UINT32>(nAt), FALSE, &fX, &fY, &Metrics)))
	{
		return(0);
	}
	const float fLine = this->line_height_();
	POINT Top{ Caret.x + this->dip_to_px_(fX - fCaretX),
		Caret.y + this->dip_to_px_(fY - fCaretY) - this->dip_to_px_(fLine / 2.0f) };
	::ClientToScreen(this->m_hWnd, &Top);
	pOut->pt = Top;
	pOut->cLineHeight = static_cast<UINT>(this->dip_to_px_(fLine));
	this->GetClientRect(&pOut->rcDocument);
	::MapWindowPoints(this->m_hWnd, nullptr, reinterpret_cast<POINT*>(&pOut->rcDocument), 2);
	return(1);
}

std::size_t C_TEXT_EDITOR::preedit_anchor_(std::size_t _nParagraph) const
{
	const std::size_t nAt = m_bReconverting ? m_Buffer.Selection().nStart : m_Buffer.Cursor();
	return(nAt - m_Buffer.ParagraphStart(_nParagraph));
}

std::size_t C_TEXT_EDITOR::preedit_hidden_() const noexcept
{
	if (!m_bReconverting) { return(0); }
	const S_TEXT_RANGE Selection = m_Buffer.Selection();
	return(Selection.nEnd - Selection.nStart);
}

std::vector<RECT> C_TEXT_EDITOR::RangeRects(std::size_t _nStart, std::size_t _nEnd)
{
	std::vector<RECT> Result;
	const std::size_t nEnd = (std::min)(_nEnd, m_Buffer.Length());
	if (_nStart >= nEnd || !this->has_services_() || !this->m_hWnd || !this->has_area_()) { return(Result); }
	const float fLine = this->line_height_();
	const float fWidth = this->client_width_dip_();
	const float fHeight = this->client_height_dip_();
	float fTop = EDITOR_INSET_DIP - static_cast<float>(m_nTopLine) * fLine;
	for (std::size_t i = m_nTopParagraph; i < m_Paragraphs.size() && fTop < fHeight; ++i)
	{
		const auto pLayout = this->layout_for_(i);
		if (!pLayout) { break; }
		const std::size_t nStart = m_Buffer.ParagraphStart(i);
		const std::size_t nFrom = (std::max)(_nStart, nStart);
		const std::size_t nTo = (std::min)(nEnd, nStart + m_Buffer.ParagraphLength(i));
		if (nFrom < nTo)
		{
			const UINT32 nFirst = static_cast<UINT32>(this->display_offset_(i, nFrom - nStart));
			const UINT32 nCount = static_cast<UINT32>(this->display_offset_(i, nTo - nStart)) - nFirst;
			UINT32 nBoxes = 0;
			const float fLeft = EDITOR_INSET_DIP - m_fScrollX;
			pLayout->HitTestTextRange(nFirst, nCount, fLeft, fTop, nullptr, 0, &nBoxes);
			std::vector<DWRITE_HIT_TEST_METRICS> Boxes(nBoxes);
			if (nBoxes != 0 && SUCCEEDED(pLayout->HitTestTextRange(nFirst, nCount, fLeft, fTop,
				Boxes.data(), nBoxes, &nBoxes)))
			{
				for (const DWRITE_HIT_TEST_METRICS& Box : Boxes)
				{
					// 보이는 영역 밖은 잘라 낸다.
					const float fBoxTop = (std::max)(Box.top, EDITOR_INSET_DIP);
					const float fBoxBottom = (std::min)(Box.top + Box.height, fHeight);
					const float fBoxLeft = (std::max)(Box.left, 0.0f);
					const float fBoxRight = (std::min)(Box.left + Box.width, fWidth);
					if (fBoxBottom <= fBoxTop || fBoxRight <= fBoxLeft) { continue; }
					Result.push_back(RECT{ this->dip_to_px_(fBoxLeft), this->dip_to_px_(fBoxTop),
						this->dip_to_px_(fBoxRight), this->dip_to_px_(fBoxBottom) });
				}
			}
		}
		fTop += static_cast<float>(m_Paragraphs[i].nLines) * fLine;
	}
	return(Result);
}

void C_TEXT_EDITOR::ScrollToPosition(std::size_t _nPosition, bool _bTop)
{
	if (!this->m_hWnd || !this->has_area_()) { return; }
	const std::size_t nPosition = (std::min)(_nPosition, m_Buffer.Length());
	S_LINE_POSITION At{ m_Buffer.ParagraphAt(nPosition), 0 };
	const auto pLayout = this->layout_for_(At.nParagraph);
	if (pLayout)
	{
		At.nLine = line_of(line_metrics(pLayout.Get()),
			this->display_offset_(At.nParagraph, nPosition - m_Buffer.ParagraphStart(At.nParagraph)));
	}
	if (!_bTop) { this->walk_lines_(&At, -static_cast<long long>(this->PageLines() - 1)); }
	m_nTopParagraph = At.nParagraph;
	m_nTopLine = At.nLine;
	this->after_scroll_();
}

bool C_TEXT_EDITOR::insert_(std::u16string_view _sText, E_EDIT_GROUPING _eGrouping, E_TEXT_INPUT_SOURCE _eSource)
{
	std::vector<S_EDIT_DELTA> Deltas;
	if (!m_Buffer.Insert(_sText, _eGrouping, &Deltas)) { return(false); }
	this->apply_change_(Deltas, _eSource);
	return(true);
}

void C_TEXT_EDITOR::erase_(S_TEXT_RANGE _Range, E_EDIT_GROUPING _eGrouping)
{
	std::vector<S_EDIT_DELTA> Deltas;
	if (m_Buffer.Erase(_Range, _eGrouping, &Deltas)) { this->apply_change_(Deltas, E_TEXT_INPUT_SOURCE::None); }
}

void C_TEXT_EDITOR::backspace_()
{
	if (m_Buffer.HasSelection()) { this->erase_(m_Buffer.Selection(), E_EDIT_GROUPING::Block); }
	else { this->erase_(m_Buffer.BackspaceRange(), E_EDIT_GROUPING::Mergeable); }
}

void C_TEXT_EDITOR::delete_forward_()
{
	if (m_Buffer.HasSelection())
	{
		this->erase_(m_Buffer.Selection(), E_EDIT_GROUPING::Block);
		return;
	}
	const std::size_t nCursor = m_Buffer.Cursor();
	this->erase_(S_TEXT_RANGE{ nCursor, this->next_cluster_(nCursor) }, E_EDIT_GROUPING::Mergeable);
}

void C_TEXT_EDITOR::delete_word_(bool _bForward)
{
	if (m_Buffer.HasSelection())
	{
		this->erase_(m_Buffer.Selection(), E_EDIT_GROUPING::Block);
		return;
	}
	const std::size_t nCursor = m_Buffer.Cursor();
	const S_TEXT_RANGE Range = _bForward
		? S_TEXT_RANGE{ nCursor, m_Buffer.NextWordStop(nCursor) }
		: S_TEXT_RANGE{ m_Buffer.PreviousWordStop(nCursor), nCursor };
	this->erase_(Range, E_EDIT_GROUPING::Block);
}

void C_TEXT_EDITOR::apply_change_(const std::vector<S_EDIT_DELTA>& _Deltas, E_TEXT_INPUT_SOURCE _eSource,
	bool _bScrollToCaret)
{
	if (_Deltas.empty()) { return; }
	// 문단 번호가 밀리기 전에 옛 조합 배치를 버린다.
	this->forget_preedit_layout_();
	std::size_t nAdded = 0;
	for (const S_EDIT_DELTA& Delta : _Deltas)
	{
		this->splice_(Delta);
		nAdded += Delta.nInserted;
	}
	m_PreferredX.reset();
	m_bReconverting = false;
	m_bReconvertEnded = false;
	this->touch_preedit_();
	this->refresh_view_(_bScrollToCaret);
	this->raise_uia_(UIA_Text_TextChangedEventId);
	this->raise_uia_(UIA_Text_TextSelectionChangedEventId);
	// 핸들러는 LoadText·SetFocus 로 재진입할 수 있다. 여기 뒤에는 아무것도 하지 않는다.
	if (m_Handler)
	{
		const ContentChangedHandler Handler = m_Handler;
		Handler(S_TEXT_CHANGE{ _eSource, nAdded });
	}
}

void C_TEXT_EDITOR::splice_(const S_EDIT_DELTA& _Delta)
{
	const std::size_t nFirst = _Delta.nFirstParagraph;
	const auto itFirst = m_Paragraphs.begin() + static_cast<std::ptrdiff_t>(nFirst);
	const auto itLast = itFirst + static_cast<std::ptrdiff_t>(_Delta.nRemovedParagraphs);
	for (auto it = itFirst; it != itLast; ++it)
	{
		if (it->pLayout) { --m_nLayouts; }
	}
	const auto itAt = m_Paragraphs.erase(itFirst, itLast);
	m_Paragraphs.insert(itAt, _Delta.nInsertedParagraphs, S_PARAGRAPH_LAYOUT{});
	// 첫 보이는 줄의 문단을 따라간다.
	if (m_nTopParagraph >= nFirst + _Delta.nRemovedParagraphs)
	{
		m_nTopParagraph = m_nTopParagraph - _Delta.nRemovedParagraphs + _Delta.nInsertedParagraphs;
	}
	else if (m_nTopParagraph >= nFirst)
	{
		m_nTopParagraph = nFirst + (std::min)(m_nTopParagraph - nFirst, _Delta.nInsertedParagraphs - 1);
	}
}

void C_TEXT_EDITOR::select_(std::size_t _nAnchor, std::size_t _nCursor, bool _bKeepPreferredX)
{
	const std::size_t nOldAnchor = m_Buffer.Anchor();
	const std::size_t nOldCursor = m_Buffer.Cursor();
	m_bReconverting = false;
	m_bReconvertEnded = false;
	m_Buffer.SetSelection(_nAnchor, _nCursor);
	if (!_bKeepPreferredX) { m_PreferredX.reset(); }
	if (!m_sPreedit.empty()) { this->touch_preedit_(); }
	this->refresh_view_(true);
	if (m_Buffer.Anchor() != nOldAnchor || m_Buffer.Cursor() != nOldCursor)
	{
		this->raise_uia_(UIA_Text_TextSelectionChangedEventId);
	}
}

void C_TEXT_EDITOR::refresh_view_(bool _bScrollToCaret)
{
	if (!this->m_hWnd) { return; }
	if (!this->has_area_())
	{
		// 배치할 수 없으므로 커서 따라가기는 크기를 받은 뒤에 한다.
		m_bCaretScrollPending = m_bCaretScrollPending || _bScrollToCaret;
		this->update_scroll_bar_();
		this->Invalidate(FALSE);
		return;
	}
	this->ensure_counts_();
	if (_bScrollToCaret)
	{
		this->scroll_to_caret_();
		this->scroll_x_to_caret_();
	}
	this->clamp_top_();
	this->update_scroll_bar_();
	this->restart_caret_();
	this->place_caret_();
	this->Invalidate(FALSE);
}

void C_TEXT_EDITOR::after_scroll_()
{
	if (!this->m_hWnd) { return; }
	this->ensure_counts_();
	this->clamp_top_();
	this->update_scroll_bar_();
	this->place_caret_();
	this->Invalidate(FALSE);
}

bool C_TEXT_EDITOR::handle_key_(UINT _nKey, bool _bControl, bool _bShift, bool _bAlt)
{
	// Alt 조합은 WM_SYSKEYDOWN 몫이고 Ctrl+Alt(AltGr)는 글자로 온다.
	if (_bAlt) { return(false); }
	const std::size_t nCursor = m_Buffer.Cursor();
	const auto move = [this, _bShift](std::size_t _nTo)
	{
		this->select_(_bShift ? m_Buffer.Anchor() : _nTo, _nTo, false);
	};
	const bool bCollapse = !_bShift && m_Buffer.HasSelection();
	switch (_nKey)
	{
	case VK_LEFT:
		move(_bControl ? m_Buffer.PreviousWordStop(nCursor)
			: bCollapse ? m_Buffer.Selection().nStart : this->previous_cluster_(nCursor));
		return(true);
	case VK_RIGHT:
		move(_bControl ? m_Buffer.NextWordStop(nCursor)
			: bCollapse ? m_Buffer.Selection().nEnd : this->next_cluster_(nCursor));
		return(true);
	case VK_UP:
	case VK_DOWN:
		if (_bControl) { return(false); }
		this->move_vertical_(_nKey == VK_UP ? -1 : 1, _bShift, false);
		return(true);
	case VK_PRIOR:
	case VK_NEXT:
		if (_bControl) { return(false); }
		this->move_vertical_(_nKey == VK_PRIOR ? -static_cast<long long>(this->page_step_())
			: static_cast<long long>(this->page_step_()), _bShift, true);
		return(true);
	case VK_HOME:
		move(_bControl ? 0 : this->line_edge_(false));
		return(true);
	case VK_END:
		move(_bControl ? m_Buffer.Length() : this->line_edge_(true));
		return(true);
	case VK_DELETE:
		if (_bShift && !_bControl) { this->Cut(); }
		else if (_bControl) { this->delete_word_(true); }
		else { this->delete_forward_(); }
		return(true);
	case VK_INSERT:
		if (_bControl && !_bShift) { this->Copy(); return(true); }
		if (_bShift && !_bControl) { this->Paste(); return(true); }
		return(false);
	case VK_BACK:
		// Backspace 는 WM_CHAR 0x08 에서 한다. Ctrl+Backspace 뒤의 문자는 0x7F 라 버려진다.
		if (!_bControl) { return(false); }
		this->delete_word_(false);
		return(true);
	case L'A':
		if (!_bControl || _bShift) { return(false); }
		this->SelectAll();
		return(true);
	case L'C':
		if (!_bControl || _bShift) { return(false); }
		this->Copy();
		return(true);
	case L'X':
		if (!_bControl || _bShift) { return(false); }
		this->Cut();
		return(true);
	case L'V':
		if (!_bControl || _bShift) { return(false); }
		this->Paste();
		return(true);
	case L'Z':
		if (!_bControl) { return(false); }
		if (_bShift) { this->Redo(); }
		else { this->Undo(); }
		return(true);
	case L'Y':
		if (!_bControl || _bShift) { return(false); }
		this->Redo();
		return(true);
	default:
		return(false);
	}
}

void C_TEXT_EDITOR::move_vertical_(long long _nLines, bool _bShift, bool _bPage)
{
	const S_LINE_POSITION Caret = this->caret_line_();
	if (!m_PreferredX)
	{
		m_PreferredX = this->has_services_() ? this->caret_x_()
			: static_cast<float>(m_Buffer.Cursor() - m_Buffer.ParagraphStart(Caret.nParagraph));
	}
	const float fX = *m_PreferredX;
	S_LINE_POSITION Target = Caret;
	if (this->walk_lines_(&Target, _nLines) == 0)
	{
		// 첫 줄의 위, 끝 줄의 아래: Shift 가 있을 때만 문서 처음·끝까지 늘린다.
		if (!_bPage && _bShift) { this->select_(m_Buffer.Anchor(), _nLines < 0 ? 0 : m_Buffer.Length(), false); }
		return;
	}
	if (_bPage)
	{
		S_LINE_POSITION Top{ m_nTopParagraph, m_nTopLine };
		this->walk_lines_(&Top, _nLines);
		m_nTopParagraph = Top.nParagraph;
		m_nTopLine = Top.nLine;
	}
	const std::size_t nTo = this->has_services_()
		? this->position_in_line_(Target.nParagraph, Target.nLine, fX)
		: m_Buffer.ParagraphStart(Target.nParagraph)
			+ (std::min)(static_cast<std::size_t>(fX), m_Buffer.ParagraphLength(Target.nParagraph));
	this->select_(_bShift ? m_Buffer.Anchor() : nTo, nTo, true);
}

std::size_t C_TEXT_EDITOR::line_edge_(bool _bEnd)
{
	const S_LINE_POSITION Caret = this->caret_line_();
	const std::size_t nStart = m_Buffer.ParagraphStart(Caret.nParagraph);
	const auto pLayout = this->layout_for_(Caret.nParagraph);
	if (!pLayout) { return(_bEnd ? nStart + m_Buffer.ParagraphLength(Caret.nParagraph) : nStart); }
	const std::vector<DWRITE_LINE_METRICS> Lines = line_metrics(pLayout.Get());
	if (Lines.empty()) { return(nStart); }
	const std::size_t nLine = (std::min)(Caret.nLine, Lines.size() - 1);
	std::size_t nLineStart = 0;
	for (std::size_t i = 0; i < nLine; ++i) { nLineStart += Lines[i].length; }
	const std::size_t nOffset = _bEnd
		? line_end(Lines, nLine, nLineStart, this->display_text_(Caret.nParagraph))
		: nLineStart;
	return(nStart + this->buffer_offset_(Caret.nParagraph, nOffset));
}

std::size_t C_TEXT_EDITOR::next_cluster_(std::size_t _nPosition)
{
	const std::size_t nLength = m_Buffer.Length();
	if (_nPosition >= nLength) { return(nLength); }
	const std::size_t nParagraph = m_Buffer.ParagraphAt(_nPosition);
	const std::size_t nStart = m_Buffer.ParagraphStart(nParagraph);
	const std::size_t nUnits = m_Buffer.ParagraphLength(nParagraph);
	if (_nPosition - nStart >= nUnits || !this->prepare_breaks_(nStart, nUnits)) { return(_nPosition + 1); }
	const int32_t nNext = ::ubrk_following(m_pBreak, static_cast<int32_t>(_nPosition - nStart));
	return(nStart + (nNext == UBRK_DONE ? nUnits : static_cast<std::size_t>(nNext)));
}

std::size_t C_TEXT_EDITOR::previous_cluster_(std::size_t _nPosition)
{
	if (_nPosition == 0) { return(0); }
	const std::size_t nParagraph = m_Buffer.ParagraphAt(_nPosition);
	const std::size_t nStart = m_Buffer.ParagraphStart(nParagraph);
	const std::size_t nUnits = m_Buffer.ParagraphLength(nParagraph);
	if (_nPosition == nStart || !this->prepare_breaks_(nStart, nUnits)) { return(_nPosition - 1); }
	const int32_t nPrevious = ::ubrk_preceding(m_pBreak, static_cast<int32_t>(_nPosition - nStart));
	return(nStart + (nPrevious == UBRK_DONE ? 0 : static_cast<std::size_t>(nPrevious)));
}

bool C_TEXT_EDITOR::prepare_breaks_(std::size_t _nStart, std::size_t _nLength)
{
	UErrorCode eStatus = U_ZERO_ERROR;
	if (!m_pBreak) { m_pBreak = ::ubrk_open(UBRK_CHARACTER, "", nullptr, 0, &eStatus); }
	if (!m_pBreak || U_FAILURE(eStatus)) { return(false); }
	::ubrk_setText(m_pBreak, reinterpret_cast<const UChar*>(m_Buffer.Raw().data() + _nStart),
		static_cast<int32_t>(_nLength), &eStatus);
	return(!U_FAILURE(eStatus));
}

bool C_TEXT_EDITOR::has_services_() const noexcept
{
	return(m_pDevice && m_pBrushCache && m_pText);
}

bool C_TEXT_EDITOR::has_area_() const
{
	RECT Client{};
	return(::GetClientRect(this->m_hWnd, &Client) != FALSE && Client.right > 0 && Client.bottom > 0);
}

IDWriteTextFormat* C_TEXT_EDITOR::format_() const
{
	return(this->has_services_() ? m_pText->GetFormat(m_sFontFamily.c_str(), m_fFontSizeDip) : nullptr);
}

float C_TEXT_EDITOR::line_height_() const
{
	if (m_fLineHeightDip <= 0.0f)
	{
		IDWriteTextFormat* pFormat = this->format_();
		if (pFormat)
		{
			const d2d::C_D2D_TEXT_LAYOUT Sample = m_pText->CreateLayout(L"Ag가", pFormat, 10000.0f);
			const std::vector<DWRITE_LINE_METRICS> Lines = Sample.GetLineMetrics();
			if (!Lines.empty())
			{
				// 줄 간격은 줄 높이에 곱하고 글자는 늘어난 높이의 가운데에 둔다.
				m_fLineHeightDip = Lines.front().height * m_fLineSpacing;
				m_fBaselineDip = Lines.front().baseline + (m_fLineHeightDip - Lines.front().height) / 2.0f;
			}
		}
	}
	return(m_fLineHeightDip > 0.0f ? m_fLineHeightDip : std::ceil(m_fFontSizeDip * 4.0f / 3.0f) * m_fLineSpacing);
}

float C_TEXT_EDITOR::client_width_dip_() const
{
	RECT Client{};
	::GetClientRect(this->m_hWnd, &Client);
	return(this->px_to_dip_(Client.right));
}

float C_TEXT_EDITOR::client_height_dip_() const
{
	RECT Client{};
	::GetClientRect(this->m_hWnd, &Client);
	return(this->px_to_dip_(Client.bottom));
}

float C_TEXT_EDITOR::text_width_dip_() const
{
	return((std::max)(1.0f, this->client_width_dip_() - 2.0f * EDITOR_INSET_DIP));
}

float C_TEXT_EDITOR::px_to_dip_(LONG _nPixels) const noexcept
{
	return(static_cast<float>(_nPixels) * 96.0f / static_cast<float>(m_nDpi));
}

LONG C_TEXT_EDITOR::dip_to_px_(float _fDip) const noexcept
{
	return(static_cast<LONG>(std::lround(_fDip * static_cast<float>(m_nDpi) / 96.0f)));
}

void C_TEXT_EDITOR::resolve_font_()
{
	// 글꼴 이름은 카드 목록과 같은 대체 순서다.
	NONCLIENTMETRICSW Metrics{};
	Metrics.cbSize = sizeof(Metrics);
	if (::SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(Metrics), &Metrics, 0,
		USER_DEFAULT_SCREEN_DPI) != FALSE)
	{
		m_sFontFamily = Metrics.lfMessageFont.lfFaceName;
	}
	if (m_sFontFamily.empty()) { m_sFontFamily = L"Segoe UI"; }
	m_fFontSizeDip = EDITOR_FONT_SIZE_DIP;
}

void C_TEXT_EDITOR::capture_palette_()
{
	m_nBaseColor = to_argb(::GetSysColor(COLOR_WINDOW));
	m_nTextColor = to_argb(::GetSysColor(COLOR_WINDOWTEXT));
	m_nHighlightColor = to_argb(::GetSysColor(COLOR_HIGHLIGHT));
	m_nHighlightTextColor = to_argb(::GetSysColor(COLOR_HIGHLIGHTTEXT));
	m_nPlaceholderColor = to_argb(::GetSysColor(COLOR_GRAYTEXT));
}

void C_TEXT_EDITOR::rebuild_paragraphs_()
{
	m_Paragraphs.assign(m_Buffer.ParagraphCount(), S_PARAGRAPH_LAYOUT{});
	m_nLayouts = 0;
	m_nPreeditParagraph.reset();
}

void C_TEXT_EDITOR::reset_layouts_() noexcept
{
	for (std::size_t i = 0; i < m_Paragraphs.size(); ++i) { this->invalidate_paragraph_(i); }
}

void C_TEXT_EDITOR::invalidate_paragraph_(std::size_t _nParagraph) noexcept
{
	S_PARAGRAPH_LAYOUT& Entry = m_Paragraphs[_nParagraph];
	if (Entry.pLayout) { --m_nLayouts; }
	Entry.pLayout.Reset();
	Entry.nLines = 1;
	Entry.fWidth = 0.0f;
	Entry.bMeasured = false;
}

void C_TEXT_EDITOR::trim_layouts_()
{
	// 넘칠 때마다 훑지 않게 상한의 두 배에서 한 번에 버린다.
	const std::size_t nPage = static_cast<std::size_t>(this->PageLines());
	const std::size_t nLimit = (std::max)(EDITOR_LAYOUT_CACHE_LIMIT, 2 * nPage + 64);
	if (m_nLayouts <= 2 * nLimit) { return; }
	const std::size_t nFirst = m_nTopParagraph > 32 ? m_nTopParagraph - 32 : 0;
	const std::size_t nLast = m_nTopParagraph + nPage + 64;
	for (std::size_t i = 0; i < m_Paragraphs.size(); ++i)
	{
		if ((i < nFirst || i > nLast) && m_Paragraphs[i].pLayout)
		{
			m_Paragraphs[i].pLayout.Reset();
			--m_nLayouts;
		}
	}
}

bool C_TEXT_EDITOR::is_preedit_paragraph_(std::size_t _nParagraph) const
{
	return(!m_sPreedit.empty() && m_Buffer.ParagraphAt(m_Buffer.Cursor()) == _nParagraph);
}

void C_TEXT_EDITOR::forget_preedit_layout_() noexcept
{
	if (m_nPreeditParagraph && *m_nPreeditParagraph < m_Paragraphs.size())
	{
		this->invalidate_paragraph_(*m_nPreeditParagraph);
	}
	m_nPreeditParagraph.reset();
}

void C_TEXT_EDITOR::touch_preedit_()
{
	this->forget_preedit_layout_();
	if (!m_sPreedit.empty())
	{
		m_nPreeditParagraph = m_Buffer.ParagraphAt(m_Buffer.Cursor());
		this->invalidate_paragraph_(*m_nPreeditParagraph);
	}
}

std::wstring C_TEXT_EDITOR::display_text_(std::size_t _nParagraph) const
{
	const std::size_t nStart = m_Buffer.ParagraphStart(_nParagraph);
	std::wstring sText = to_wide(m_Buffer.Raw().substr(nStart, m_Buffer.ParagraphLength(_nParagraph)));
	if (this->is_preedit_paragraph_(_nParagraph))
	{
		sText.replace(this->preedit_anchor_(_nParagraph), this->preedit_hidden_(), m_sPreedit);
	}
	return(sText);
}

std::size_t C_TEXT_EDITOR::display_offset_(std::size_t _nParagraph, std::size_t _nLocal) const
{
	if (!this->is_preedit_paragraph_(_nParagraph)) { return(_nLocal); }
	const std::size_t nAnchor = this->preedit_anchor_(_nParagraph);
	if (_nLocal <= nAnchor) { return(_nLocal); }
	const std::size_t nHidden = this->preedit_hidden_();
	return(_nLocal >= nAnchor + nHidden ? _nLocal - nHidden + m_sPreedit.size() : nAnchor);
}

std::size_t C_TEXT_EDITOR::buffer_offset_(std::size_t _nParagraph, std::size_t _nDisplay) const
{
	if (!this->is_preedit_paragraph_(_nParagraph)) { return(_nDisplay); }
	const std::size_t nAnchor = this->preedit_anchor_(_nParagraph);
	if (_nDisplay <= nAnchor) { return(_nDisplay); }
	return(_nDisplay <= nAnchor + m_sPreedit.size() ? nAnchor
		: _nDisplay - m_sPreedit.size() + this->preedit_hidden_());
}

std::size_t C_TEXT_EDITOR::caret_offset_(std::size_t _nParagraph) const
{
	if (!this->is_preedit_paragraph_(_nParagraph))
	{
		return(m_Buffer.Cursor() - m_Buffer.ParagraphStart(_nParagraph));
	}
	return(this->preedit_anchor_(_nParagraph) + static_cast<std::size_t>(m_nPreeditCursor));
}

Microsoft::WRL::ComPtr<IDWriteTextLayout> C_TEXT_EDITOR::build_layout_(std::size_t _nParagraph)
{
	Microsoft::WRL::ComPtr<IDWriteTextLayout> pLayout;
	IDWriteTextFormat* pFormat = this->format_();
	// 크기를 받기 전의 창에서 배치하면 글자마다 한 줄이 돼 큰 문단에서 오래 걸린다.
	if (!pFormat || !this->m_hWnd || !this->has_area_()) { return(pLayout); }
	std::wstring sText = this->display_text_(_nParagraph);
	// 래퍼가 NUL 종단 문자열을 받는다. 길이가 같아 위치는 그대로다.
	std::replace(sText.begin(), sText.end(), L'\0', L'\uFFFD');
	const d2d::C_D2D_TEXT_LAYOUT Layout = m_pText->CreateLayout(sText.c_str(), pFormat, this->text_width_dip_());
	if (!Layout.IsValid()) { return(pLayout); }
	pLayout = Layout.Get();
	pLayout->SetIncrementalTabStop(EDITOR_TAB_STOP_DIP);
	if (!m_bWrap) { pLayout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); }
	const float fLine = this->line_height_();
	pLayout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, fLine, m_fBaselineDip);
	if (this->is_preedit_paragraph_(_nParagraph))
	{
		const DWRITE_TEXT_RANGE Range{
			static_cast<UINT32>(this->preedit_anchor_(_nParagraph)),
			static_cast<UINT32>(m_sPreedit.size()) };
		pLayout->SetUnderline(TRUE, Range);
	}
	return(pLayout);
}

Microsoft::WRL::ComPtr<IDWriteTextLayout> C_TEXT_EDITOR::lay_out_(std::size_t _nParagraph, bool _bKeep)
{
	S_PARAGRAPH_LAYOUT& Entry = m_Paragraphs[_nParagraph];
	const auto pLayout = this->build_layout_(_nParagraph);
	if (!pLayout) { return(pLayout); }
	DWRITE_TEXT_METRICS Metrics{};
	if (SUCCEEDED(pLayout->GetMetrics(&Metrics)))
	{
		Entry.nLines = (std::max<std::size_t>)(1, Metrics.lineCount);
		Entry.fWidth = Metrics.widthIncludingTrailingWhitespace;
	}
	Entry.bMeasured = true;
	if (_bKeep)
	{
		Entry.pLayout = pLayout;
		++m_nLayouts;
		this->trim_layouts_();
	}
	return(pLayout);
}

void C_TEXT_EDITOR::measure_(std::size_t _nParagraph, bool _bKeep)
{
	S_PARAGRAPH_LAYOUT& Entry = m_Paragraphs[_nParagraph];
	// 빈 문단은 배치 없이 한 줄이다.
	if (m_Buffer.ParagraphLength(_nParagraph) == 0 && !this->is_preedit_paragraph_(_nParagraph))
	{
		Entry.nLines = 1;
		Entry.fWidth = 0.0f;
		Entry.bMeasured = true;
		return;
	}
	this->lay_out_(_nParagraph, _bKeep);
}

Microsoft::WRL::ComPtr<IDWriteTextLayout> C_TEXT_EDITOR::layout_for_(std::size_t _nParagraph)
{
	const S_PARAGRAPH_LAYOUT& Entry = m_Paragraphs[_nParagraph];
	return(Entry.pLayout ? Entry.pLayout : this->lay_out_(_nParagraph, true));
}

std::size_t C_TEXT_EDITOR::lines_of_(std::size_t _nParagraph)
{
	if (!this->has_services_()) { return(1); }
	if (!m_Paragraphs[_nParagraph].bMeasured) { this->measure_(_nParagraph, true); }
	return(m_Paragraphs[_nParagraph].nLines);
}

void C_TEXT_EDITOR::ensure_counts_()
{
	if (!this->has_services_() || !this->m_hWnd || m_Buffer.Length() > EDITOR_EXACT_COUNT_LIMIT) { return; }
	const std::size_t nVisibleEnd = m_nTopParagraph + static_cast<std::size_t>(this->PageLines()) + 8;
	for (std::size_t i = 0; i < m_Paragraphs.size(); ++i)
	{
		if (!m_Paragraphs[i].bMeasured) { this->measure_(i, i >= m_nTopParagraph && i <= nVisibleEnd); }
	}
}

// CEILING: 줄 번호의 누적합은 문단 수에 비례한다. 거대한 한 문단은 배치 하나다.
std::size_t C_TEXT_EDITOR::total_lines_() const noexcept
{
	std::size_t nLines = 0;
	for (const S_PARAGRAPH_LAYOUT& Entry : m_Paragraphs) { nLines += Entry.nLines; }
	return(nLines);
}

std::size_t C_TEXT_EDITOR::global_line_(const S_LINE_POSITION& _At) const noexcept
{
	std::size_t nLine = _At.nLine;
	for (std::size_t i = 0; i < _At.nParagraph && i < m_Paragraphs.size(); ++i) { nLine += m_Paragraphs[i].nLines; }
	return(nLine);
}

void C_TEXT_EDITOR::set_top_global_(std::size_t _nLine)
{
	std::size_t nParagraph = 0;
	std::size_t nLine = _nLine;
	while (nParagraph + 1 < m_Paragraphs.size() && nLine >= m_Paragraphs[nParagraph].nLines)
	{
		nLine -= m_Paragraphs[nParagraph].nLines;
		++nParagraph;
	}
	m_nTopParagraph = nParagraph;
	// 배치하지 않은 문단의 줄 수는 추정치라 배치한 뒤의 실제 줄 수로 자른다.
	m_nTopLine = (std::min)(nLine, this->lines_of_(nParagraph) - 1);
}

long long C_TEXT_EDITOR::walk_lines_(S_LINE_POSITION* _pAt, long long _nDelta)
{
	long long nMoved = 0;
	while (nMoved < _nDelta)
	{
		const std::size_t nLines = this->lines_of_(_pAt->nParagraph);
		if (_pAt->nLine + 1 < nLines)
		{
			const std::size_t nStep = (std::min)(nLines - 1 - _pAt->nLine, static_cast<std::size_t>(_nDelta - nMoved));
			_pAt->nLine += nStep;
			nMoved += static_cast<long long>(nStep);
		}
		else if (_pAt->nParagraph + 1 < m_Paragraphs.size())
		{
			++_pAt->nParagraph;
			_pAt->nLine = 0;
			++nMoved;
		}
		else
		{
			break;
		}
	}
	while (nMoved > _nDelta)
	{
		if (_pAt->nLine > 0)
		{
			const std::size_t nStep = (std::min)(_pAt->nLine, static_cast<std::size_t>(nMoved - _nDelta));
			_pAt->nLine -= nStep;
			nMoved -= static_cast<long long>(nStep);
		}
		else if (_pAt->nParagraph > 0)
		{
			--_pAt->nParagraph;
			_pAt->nLine = this->lines_of_(_pAt->nParagraph) - 1;
			--nMoved;
		}
		else
		{
			break;
		}
	}
	return(nMoved);
}

C_TEXT_EDITOR::S_LINE_POSITION C_TEXT_EDITOR::caret_line_()
{
	S_LINE_POSITION At{ m_Buffer.ParagraphAt(m_Buffer.Cursor()), 0 };
	const auto pLayout = this->layout_for_(At.nParagraph);
	if (pLayout) { At.nLine = line_of(line_metrics(pLayout.Get()), this->caret_offset_(At.nParagraph)); }
	return(At);
}

float C_TEXT_EDITOR::caret_x_()
{
	const std::size_t nParagraph = m_Buffer.ParagraphAt(m_Buffer.Cursor());
	const auto pLayout = this->layout_for_(nParagraph);
	float fX = 0.0f;
	float fY = 0.0f;
	DWRITE_HIT_TEST_METRICS Metrics{};
	if (pLayout)
	{
		pLayout->HitTestTextPosition(static_cast<UINT32>(this->caret_offset_(nParagraph)), FALSE, &fX, &fY, &Metrics);
	}
	return(fX);
}

std::size_t C_TEXT_EDITOR::position_in_line_(std::size_t _nParagraph, std::size_t _nLine, float _fX)
{
	const std::size_t nStart = m_Buffer.ParagraphStart(_nParagraph);
	const auto pLayout = this->layout_for_(_nParagraph);
	if (!pLayout) { return(nStart); }
	const std::vector<DWRITE_LINE_METRICS> Lines = line_metrics(pLayout.Get());
	if (Lines.empty()) { return(nStart); }
	const std::size_t nLine = (std::min)(_nLine, Lines.size() - 1);
	std::size_t nLineStart = 0;
	for (std::size_t i = 0; i < nLine; ++i) { nLineStart += Lines[i].length; }

	BOOL bTrailing = FALSE;
	BOOL bInside = FALSE;
	DWRITE_HIT_TEST_METRICS Metrics{};
	if (FAILED(pLayout->HitTestPoint(_fX, (static_cast<float>(nLine) + 0.5f) * this->line_height_(),
		&bTrailing, &bInside, &Metrics)))
	{
		return(nStart + this->buffer_offset_(_nParagraph, nLineStart));
	}
	std::size_t nOffset = static_cast<std::size_t>(Metrics.textPosition) + (bTrailing ? Metrics.length : 0u);
	nOffset = (std::max)(nOffset, nLineStart);
	nOffset = (std::min)(nOffset, line_end(Lines, nLine, nLineStart, this->display_text_(_nParagraph)));
	return(nStart + this->buffer_offset_(_nParagraph, nOffset));
}

void C_TEXT_EDITOR::scroll_to_caret_()
{
	const S_LINE_POSITION Caret = this->caret_line_();
	if (Caret.nParagraph < m_nTopParagraph
		|| (Caret.nParagraph == m_nTopParagraph && Caret.nLine < m_nTopLine))
	{
		m_nTopParagraph = Caret.nParagraph;
		m_nTopLine = Caret.nLine;
		return;
	}
	// 커서가 마지막 줄이 되는 첫 줄보다 위에 있으면 그만큼만 내린다.
	S_LINE_POSITION Lowest = Caret;
	this->walk_lines_(&Lowest, -static_cast<long long>(this->PageLines() - 1));
	if (Lowest.nParagraph > m_nTopParagraph
		|| (Lowest.nParagraph == m_nTopParagraph && Lowest.nLine > m_nTopLine))
	{
		m_nTopParagraph = Lowest.nParagraph;
		m_nTopLine = Lowest.nLine;
	}
}

void C_TEXT_EDITOR::clamp_top_()
{
	m_nTopParagraph = (std::min)(m_nTopParagraph, m_Paragraphs.size() - 1);
	m_nTopLine = (std::min)(m_nTopLine, this->lines_of_(m_nTopParagraph) - 1);
	const std::size_t nTotal = this->total_lines_();
	const std::size_t nPage = static_cast<std::size_t>(this->PageLines());
	const std::size_t nMax = nTotal > nPage ? nTotal - nPage : 0;
	if (this->global_line_(S_LINE_POSITION{ m_nTopParagraph, m_nTopLine }) > nMax) { this->set_top_global_(nMax); }
	m_fScrollX = (std::min)(m_fScrollX, this->max_scroll_x_());
}

void C_TEXT_EDITOR::scroll_by_(long long _nLines)
{
	S_LINE_POSITION Top{ m_nTopParagraph, m_nTopLine };
	this->walk_lines_(&Top, _nLines);
	m_nTopParagraph = Top.nParagraph;
	m_nTopLine = Top.nLine;
	this->after_scroll_();
}

void C_TEXT_EDITOR::update_scroll_bar_()
{
	if (!this->m_hWnd) { return; }
	const std::size_t nTotal = this->total_lines_();
	SCROLLINFO Info{};
	Info.cbSize = sizeof(Info);
	// DISABLENOSCROLL 로 스크롤 바를 두어 본문 폭이 흔들리지 않게 한다.
	Info.fMask = SIF_RANGE | SIF_PAGE | SIF_POS | SIF_DISABLENOSCROLL;
	Info.nMin = 0;
	Info.nMax = static_cast<int>((std::min<std::size_t>)(nTotal - 1, INT_MAX));
	Info.nPage = static_cast<UINT>(this->PageLines());
	Info.nPos = static_cast<int>((std::min<std::size_t>)(
		this->global_line_(S_LINE_POSITION{ m_nTopParagraph, m_nTopLine }), INT_MAX));
	::SetScrollInfo(this->m_hWnd, SB_VERT, &Info, TRUE);
	this->update_horizontal_bar_();
}

// CEILING: 가로 범위는 배치해 본 문단 중 가장 넓은 폭이고 문단 수에 비례해 훑는다. 큰 문서는
// 스크롤하며 넓어진다.
float C_TEXT_EDITOR::max_scroll_x_() const
{
	if (m_bWrap || !this->m_hWnd) { return(0.0f); }
	float fWidest = 0.0f;
	for (const S_PARAGRAPH_LAYOUT& Entry : m_Paragraphs) { fWidest = (std::max)(fWidest, Entry.fWidth); }
	return((std::max)(0.0f, fWidest + 2.0f * EDITOR_INSET_DIP - this->client_width_dip_()));
}

void C_TEXT_EDITOR::set_scroll_x_(float _fX)
{
	m_fScrollX = (std::clamp)(_fX, 0.0f, this->max_scroll_x_());
	this->after_scroll_();
}

void C_TEXT_EDITOR::scroll_x_to_caret_()
{
	if (m_bWrap || m_bHoldScrollX || !this->has_services_()) { return; }
	const float fCaret = EDITOR_INSET_DIP + this->caret_x_();
	const float fWidth = this->client_width_dip_();
	// 원본 ensureCursorVisible: 커서 화소가 화면 밖일 때만 옮기고(여백 안도 보이는 자리다), 옮기면 가운데에 둔다.
	const LONG nCaret = this->dip_to_px_(fCaret - m_fScrollX);
	if (nCaret < 0 || nCaret >= this->dip_to_px_(fWidth)) { m_fScrollX = fCaret - fWidth / 2.0f; }
	m_fScrollX = (std::clamp)(m_fScrollX, 0.0f, this->max_scroll_x_());
}

void C_TEXT_EDITOR::update_horizontal_bar_()
{
	if (!this->m_hWnd) { return; }
	const bool bNeeded = !m_bWrap && this->has_services_() && this->has_area_() && this->max_scroll_x_() > 0.0f;
	if (bNeeded != m_bHorizontalBar)
	{
		// ShowScrollBar 는 WM_SIZE 로 다시 들어온다. 표식을 먼저 바꿔 한 번만 바꾼다.
		m_bHorizontalBar = bNeeded;
		::ShowScrollBar(this->m_hWnd, SB_HORZ, bNeeded ? TRUE : FALSE);
	}
	if (!bNeeded) { return; }
	RECT Client{};
	::GetClientRect(this->m_hWnd, &Client);
	SCROLLINFO Info{};
	Info.cbSize = sizeof(Info);
	Info.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
	Info.nMin = 0;
	Info.nMax = Client.right + this->dip_to_px_(this->max_scroll_x_()) - 1;
	Info.nPage = static_cast<UINT>(Client.right);
	Info.nPos = this->dip_to_px_(m_fScrollX);
	::SetScrollInfo(this->m_hWnd, SB_HORZ, &Info, TRUE);
}

LRESULT C_TEXT_EDITOR::OnHScroll(UINT, WPARAM _wParam, LPARAM, BOOL&)
{
	constexpr float STEP_DIP = 20.0f;
	const float fPage = this->client_width_dip_();
	switch (LOWORD(_wParam))
	{
	case SB_LINELEFT: this->set_scroll_x_(m_fScrollX - STEP_DIP); break;
	case SB_LINERIGHT: this->set_scroll_x_(m_fScrollX + STEP_DIP); break;
	case SB_PAGELEFT: this->set_scroll_x_(m_fScrollX - fPage); break;
	case SB_PAGERIGHT: this->set_scroll_x_(m_fScrollX + fPage); break;
	case SB_LEFT: this->set_scroll_x_(0.0f); break;
	case SB_RIGHT: this->set_scroll_x_(this->max_scroll_x_()); break;
	case SB_THUMBTRACK:
	case SB_THUMBPOSITION:
	{
		SCROLLINFO Info{};
		Info.cbSize = sizeof(Info);
		Info.fMask = SIF_TRACKPOS;
		if (::GetScrollInfo(this->m_hWnd, SB_HORZ, &Info) != FALSE)
		{
			this->set_scroll_x_(this->px_to_dip_(Info.nTrackPos));
		}
		break;
	}
	default: break;
	}
	return(0);
}

LRESULT C_TEXT_EDITOR::OnMouseHWheel(UINT, WPARAM _wParam, LPARAM, BOOL&)
{
	// 한 눈금은 60 DIP 다. 오른쪽이 양수다.
	m_nHWheel += GET_WHEEL_DELTA_WPARAM(_wParam);
	const int nNotches = m_nHWheel / WHEEL_DELTA;
	m_nHWheel %= WHEEL_DELTA;
	if (nNotches != 0) { this->set_scroll_x_(m_fScrollX + 60.0f * static_cast<float>(nNotches)); }
	return(0);
}

std::size_t C_TEXT_EDITOR::page_step_() const
{
	const float fLines = this->client_height_dip_() / this->line_height_();
	return(static_cast<std::size_t>((std::max)(1.0f, std::floor(fLines))));
}

void C_TEXT_EDITOR::restart_caret_()
{
	m_bCaretOn = true;
	if (!this->m_hWnd || !m_bFocused) { return; }
	const UINT nBlink = ::GetCaretBlinkTime();
	if (nBlink == 0 || nBlink == INFINITE) { ::KillTimer(this->m_hWnd, EDITOR_CARET_TIMER_ID); }
	else { ::SetTimer(this->m_hWnd, EDITOR_CARET_TIMER_ID, nBlink, nullptr); }
}

void C_TEXT_EDITOR::place_caret_()
{
	if (m_bFocused)
	{
		POINT Middle{};
		if (this->PointFromPosition(m_Buffer.Cursor(), &Middle))
		{
			::SetCaretPos(Middle.x, Middle.y - this->dip_to_px_(this->line_height_() / 2.0f));
		}
	}
	if (this->IsComposing()) { this->position_ime_(); }
}

void C_TEXT_EDITOR::position_ime_()
{
	POINT Middle{};
	if (!this->PointFromPosition(m_Buffer.Cursor(), &Middle)) { return; }
	const HIMC hContext = ::ImmGetContext(this->m_hWnd);
	if (!hContext) { return; }
	const LONG nHalf = this->dip_to_px_(this->line_height_() / 2.0f);
	COMPOSITIONFORM Composition{};
	Composition.dwStyle = CFS_POINT;
	Composition.ptCurrentPos = POINT{ Middle.x, Middle.y - nHalf };
	::ImmSetCompositionWindow(hContext, &Composition);
	CANDIDATEFORM Candidate{};
	Candidate.dwStyle = CFS_EXCLUDE;
	Candidate.ptCurrentPos = POINT{ Middle.x, Middle.y + nHalf };
	Candidate.rcArea = RECT{ Middle.x, Middle.y - nHalf, Middle.x + 1, Middle.y + nHalf };
	::ImmSetCandidateWindow(hContext, &Candidate);
	::ImmReleaseContext(this->m_hWnd, hContext);
}

void C_TEXT_EDITOR::complete_composition_()
{
	m_ImeNotifier(this->m_hWnd, CPS_COMPLETE);
}

void C_TEXT_EDITOR::cancel_composition_()
{
	if (!this->m_hWnd) { return; }
	m_bCancellingIme = true;
	m_ImeNotifier(this->m_hWnd, CPS_CANCEL);
	m_bCancellingIme = false;
}

void C_TEXT_EDITOR::drag_to_(POINT _ClientPx)
{
	// 창 밖의 점은 보이는 첫·끝 줄로 당기고, 밀어 올리기는 타이머가 한 줄씩 한다.
	RECT Client{};
	this->GetClientRect(&Client);
	POINT Point = _ClientPx;
	Point.y = (std::min<LONG>)(Point.y, (std::max<LONG>)(0, Client.bottom - 1));
	const std::size_t nHit = this->PositionFromPoint(Point);
	if (m_eDrag == E_DRAG::Character)
	{
		this->select_by_mouse_(m_Buffer.Anchor(), nHit);
		return;
	}
	const S_TEXT_RANGE Word = m_Buffer.WordAt(nHit);
	const bool bWord = Word.nStart < Word.nEnd;
	if (nHit < m_WordAnchor.nStart)
	{
		const bool bInWord = bWord && Word.nStart <= nHit && nHit < Word.nEnd;
		this->select_by_mouse_(m_WordAnchor.nEnd, bInWord ? Word.nStart : nHit);
	}
	else if (nHit > m_WordAnchor.nEnd)
	{
		this->select_by_mouse_(m_WordAnchor.nStart, bWord ? (std::max)(Word.nEnd, m_WordAnchor.nEnd) : nHit);
	}
	else
	{
		this->select_by_mouse_(m_WordAnchor.nStart, m_WordAnchor.nEnd);
	}
}

void C_TEXT_EDITOR::select_by_mouse_(std::size_t _nAnchor, std::size_t _nCursor)
{
	// 원본의 끌기·두 번 누름·선택 안 놓기는 커서를 따라 가로로 옮기지 않는다(누름과 타자만 옮긴다).
	m_bHoldScrollX = true;
	this->select_(_nAnchor, _nCursor, false);
	m_bHoldScrollX = false;
}

void C_TEXT_EDITOR::auto_scroll_()
{
	if (m_eDrag != E_DRAG::Character && m_eDrag != E_DRAG::Word) { return; }
	RECT Client{};
	this->GetClientRect(&Client);
	if (m_LastDragPoint.y < 0) { this->scroll_by_(-1); }
	else if (m_LastDragPoint.y >= Client.bottom) { this->scroll_by_(1); }
	// 원본 가로 스크롤 막대의 한 단계(20 DIP)다.
	if (m_LastDragPoint.x < 0) { this->set_scroll_x_(m_fScrollX - 20.0f); }
	else if (m_LastDragPoint.x >= Client.right) { this->set_scroll_x_(m_fScrollX + 20.0f); }
	this->drag_to_(m_LastDragPoint);
}

void C_TEXT_EDITOR::end_drag_()
{
	m_eDrag = E_DRAG::None;
	m_bDragTimer = false;
	if (this->m_hWnd) { ::KillTimer(this->m_hWnd, EDITOR_DRAG_TIMER_ID); }
}

bool C_TEXT_EDITOR::point_in_selection_(POINT _ClientPx, std::size_t _nHit)
{
	if (!m_Buffer.HasSelection()) { return(false); }
	// 가까운 쪽 위치가 아니라 점 아래 글자가 선택에 드는지 본다.
	std::size_t nUnder = _nHit;
	POINT Caret{};
	if (this->PointFromPosition(_nHit, &Caret) && _ClientPx.x < Caret.x) { nUnder = this->previous_cluster_(_nHit); }
	const S_TEXT_RANGE Selection = m_Buffer.Selection();
	return(nUnder >= Selection.nStart && nUnder < Selection.nEnd);
}

bool C_TEXT_EDITOR::ensure_target_()
{
	if (!this->has_services_() || !this->m_hWnd) { return(false); }
	ID2D1Device* pShared = m_pDevice->GetD2DDevice();
	if (!pShared) { return(false); }
	if (m_pBuiltDevice && pShared != m_pBuiltDevice.Get())
	{
		// 다른 소비자가 공유 장치를 갈았다. 브러시는 옛 장치 소속이다.
		this->release_target_();
		m_pBrushCache->OnDeviceLost();
	}
	if (m_pBuiltDevice && m_Target.IsReady()) { return(true); }
	this->release_target_();
	if (ID3D11Device* pD3d = m_pDevice->GetD3DDevice())
	{
		pD3d->GetImmediateContext(m_pBuiltContext.ReleaseAndGetAddressOf());
	}
	if (!m_Target.Initialize(m_pDevice, this->m_hWnd))
	{
		this->release_target_();
		return(false);
	}
	m_pBuiltDevice = pShared;
	m_Target.SetDpi(static_cast<float>(m_nDpi));
	return(true);
}

void C_TEXT_EDITOR::release_target_() noexcept
{
	m_Target.Shutdown();
	// 옛 장치의 지연 파괴를 끝내야 같은 창에 새 flip 스왑체인이 선다.
	if (m_pBuiltContext)
	{
		m_pBuiltContext->ClearState();
		m_pBuiltContext->Flush();
	}
	m_pBuiltContext.Reset();
	m_pBuiltDevice.Reset();
}

void C_TEXT_EDITOR::recover_device_()
{
	const bool bShared = m_pDevice->GetD2DDevice() == m_pBuiltDevice.Get();
	const bool bRetried = std::exchange(m_bRecoveringDevice, true);
	if (bShared && !bRetried)
	{
		m_pDevice->HandleDeviceLost();
		m_pBrushCache->OnDeviceLost();
	}
	this->release_target_();
	// 로스가 계속되면 무효화를 반복하지 않고 다음 WM_PAINT 에 맡긴다.
	if (!bRetried) { this->Invalidate(FALSE); }
}

bool C_TEXT_EDITOR::render_()
{
	m_Frame = S_TEXT_EDITOR_FRAME{};
	if (!this->ensure_target_()) { return(false); }
	this->ensure_counts_();
	if (!m_Target.BeginDraw()) { return(false); }
	ID2D1DeviceContext* pDc = m_Target.GetDC();
	pDc->Clear(d2d::ToColorF(m_nBaseColor));
	this->draw_(pDc);
	if (m_FrameCapture) { m_FrameCapture(pDc); }
	m_Frame.bPresented = m_Target.EndDraw(0);
	if (m_Frame.bPresented) { m_bRecoveringDevice = false; }
	else { this->recover_device_(); }
	// 큰 문서는 그리면서 줄 수가 바로잡힌다.
	this->update_scroll_bar_();
	return(m_Frame.bPresented);
}

void C_TEXT_EDITOR::draw_(ID2D1DeviceContext* _pDc)
{
	IDWriteTextFormat* pFormat = this->format_();
	if (!pFormat) { return; }
	ID2D1SolidColorBrush* pText = m_pBrushCache->GetBrush(m_nTextColor);
	ID2D1SolidColorBrush* pHighlight = m_pBrushCache->GetBrush(m_nHighlightColor);
	ID2D1SolidColorBrush* pHighlightText = m_pBrushCache->GetBrush(m_nHighlightTextColor);
	ID2D1SolidColorBrush* pPlaceholder = m_pBrushCache->GetBrush(m_nPlaceholderColor);
	if (!pText || !pHighlight || !pHighlightText || !pPlaceholder) { return; }

	const float fHeight = this->client_height_dip_();
	const float fLine = this->line_height_();
	const std::size_t nCaretParagraph = m_Buffer.ParagraphAt(m_Buffer.Cursor());
	_pDc->PushAxisAlignedClip(D2D1::RectF(0.0f, EDITOR_INSET_DIP, this->client_width_dip_(), fHeight),
		D2D1_ANTIALIAS_MODE_ALIASED);
	float fTop = EDITOR_INSET_DIP - static_cast<float>(m_nTopLine) * fLine;
	for (std::size_t i = m_nTopParagraph; i < m_Paragraphs.size() && fTop < fHeight; ++i)
	{
		const auto pLayout = this->layout_for_(i);
		if (!pLayout) { break; }
		const D2D1_POINT_2F Origin = D2D1::Point2F(EDITOR_INSET_DIP - m_fScrollX, fTop);
		_pDc->DrawTextLayout(Origin, pLayout.Get(), pText, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
		this->draw_selection_(_pDc, pLayout.Get(), i, Origin, pHighlight, pHighlightText);
		if (i == nCaretParagraph && m_bFocused && m_bCaretOn)
		{
			const std::size_t nOffset = this->caret_offset_(i);
			float fX = 0.0f;
			float fY = 0.0f;
			DWRITE_HIT_TEST_METRICS Metrics{};
			pLayout->HitTestTextPosition(static_cast<UINT32>(nOffset), FALSE, &fX, &fY, &Metrics);
			const float fCaretTop = fTop + static_cast<float>(line_of(line_metrics(pLayout.Get()), nOffset)) * fLine;
			if (fCaretTop + 0.5f >= EDITOR_INSET_DIP && fCaretTop < fHeight)
			{
				const float fPixel = 96.0f / static_cast<float>(m_nDpi);
				_pDc->FillRectangle(D2D1::RectF(Origin.x + fX, fCaretTop,
					Origin.x + fX + fPixel, fCaretTop + fLine), pText);
				m_Frame.bCaretDrawn = true;
			}
		}
		// 끌어 놓기 삽입 위치(원본 Qt 의 dnd 커서) - 포커스·깜빡임과 무관하다.
		if (m_nDropCaret && m_Buffer.ParagraphAt(*m_nDropCaret) == i)
		{
			const std::size_t nLocal = (std::min)(*m_nDropCaret - (std::min)(*m_nDropCaret, m_Buffer.ParagraphStart(i)),
				m_Buffer.ParagraphLength(i));
			const std::size_t nOffset = this->display_offset_(i, nLocal);
			float fX = 0.0f;
			float fY = 0.0f;
			DWRITE_HIT_TEST_METRICS Metrics{};
			pLayout->HitTestTextPosition(static_cast<UINT32>(nOffset), FALSE, &fX, &fY, &Metrics);
			const float fCaretTop = fTop + static_cast<float>(line_of(line_metrics(pLayout.Get()), nOffset)) * fLine;
			if (fCaretTop + 0.5f >= EDITOR_INSET_DIP && fCaretTop < fHeight)
			{
				const float fPixel = 96.0f / static_cast<float>(m_nDpi);
				_pDc->FillRectangle(D2D1::RectF(Origin.x + fX, fCaretTop,
					Origin.x + fX + fPixel, fCaretTop + fLine), pText);
				m_Frame.bDropCaretDrawn = true;
			}
		}
		if (this->is_preedit_paragraph_(i)) { m_Frame.bPreeditDrawn = true; }
		++m_Frame.nDrawnParagraphs;
		fTop += static_cast<float>(m_Paragraphs[i].nLines) * fLine;
	}
	_pDc->PopAxisAlignedClip();

	if (m_Buffer.Length() == 0)
	{
		const d2d::C_D2D_TEXT_LAYOUT Placeholder =
			m_pText->CreateLayout(EDITOR_PLACEHOLDER, pFormat, this->text_width_dip_());
		if (Placeholder.IsValid())
		{
			Placeholder.Get()->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, fLine, m_fBaselineDip);
			_pDc->DrawTextLayout(D2D1::Point2F(EDITOR_INSET_DIP, EDITOR_INSET_DIP), Placeholder.Get(), pPlaceholder,
				D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
			m_Frame.bPlaceholderDrawn = true;
		}
	}
}

void C_TEXT_EDITOR::draw_selection_(ID2D1DeviceContext* _pDc, IDWriteTextLayout* _pLayout, std::size_t _nParagraph,
	D2D1_POINT_2F _Origin, ID2D1SolidColorBrush* _pHighlight, ID2D1SolidColorBrush* _pHighlightText)
{
	const S_TEXT_RANGE Selection = m_Buffer.Selection();
	const std::size_t nStart = m_Buffer.ParagraphStart(_nParagraph);
	const std::size_t nFrom = (std::max)(Selection.nStart, nStart);
	const std::size_t nTo = (std::min)(Selection.nEnd, nStart + m_Buffer.ParagraphLength(_nParagraph));
	if (nFrom >= nTo) { return; }
	const UINT32 nFirst = static_cast<UINT32>(this->display_offset_(_nParagraph, nFrom - nStart));
	const UINT32 nLast = static_cast<UINT32>(this->display_offset_(_nParagraph, nTo - nStart));
	UINT32 nCount = 0;
	_pLayout->HitTestTextRange(nFirst, nLast - nFirst, _Origin.x, _Origin.y, nullptr, 0, &nCount);
	std::vector<DWRITE_HIT_TEST_METRICS> Boxes(nCount);
	if (nCount == 0
		|| FAILED(_pLayout->HitTestTextRange(nFirst, nLast - nFirst, _Origin.x, _Origin.y, Boxes.data(), nCount, &nCount)))
	{
		return;
	}
	const auto draw_text = [&](const D2D1_RECT_F& _Clip)
	{
		_pDc->PushAxisAlignedClip(_Clip, D2D1_ANTIALIAS_MODE_ALIASED);
		_pDc->DrawTextLayout(_Origin, _pLayout, _pHighlightText, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
		_pDc->PopAxisAlignedClip();
		++m_Frame.nHighlightDraws;
	};
	// 배치를 그릴 때마다 문단 전체 비용이 든다. 통째로 선택된 가운데 줄들은 한 번에 그린다.
	const float fWidth = this->client_width_dip_();
	const float fHeight = this->client_height_dip_();
	const float fFirstTop = Boxes.front().top;
	const float fLastTop = Boxes[nCount - 1].top;
	std::optional<D2D1_RECT_F> Middle;
	for (UINT32 i = 0; i < nCount; ++i)
	{
		const DWRITE_HIT_TEST_METRICS& Box = Boxes[i];
		const D2D1_RECT_F Area = D2D1::RectF(Box.left, Box.top, Box.left + Box.width, Box.top + Box.height);
		if (Area.bottom <= EDITOR_INSET_DIP || Area.top >= fHeight) { continue; }
		_pDc->FillRectangle(Area, _pHighlight);
		if (Box.top == fFirstTop || Box.top == fLastTop) { draw_text(Area); }
		else if (!Middle) { Middle = D2D1::RectF(0.0f, Area.top, fWidth, Area.bottom); }
		else { Middle->bottom = Area.bottom; }
	}
	if (Middle) { draw_text(*Middle); }
}
