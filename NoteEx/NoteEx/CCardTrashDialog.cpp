#include "CCardTrashDialog.h"

#include "CThreadModalGuard.h"

#include <algorithm>
#include <optional>

namespace
{
	constexpr wchar_t DIALOG_CLASS[] = L"NoteExCardTrashDialog";
	constexpr DWORD DIALOG_STYLE = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_CLIPCHILDREN;
	constexpr DWORD DIALOG_EX_STYLE = WS_EX_CONTROLPARENT | WS_EX_DLGMODALFRAME;
	// 원본 dialog.resize(560, 380)
	constexpr int CLIENT_WIDTH_DIP = 560;
	constexpr int CLIENT_HEIGHT_DIP = 380;
	constexpr int MARGIN_DIP = 11;
	constexpr int GAP_DIP = 6;
	constexpr int LABEL_DIP = 16;
	constexpr int BUTTON_DIP = 23;
	constexpr int BUTTON_WIDTH_DIP = 90;
}

C_CARD_TRASH_DIALOG::~C_CARD_TRASH_DIALOG()
{
	this->Close();
	if (m_hFont) { ::DeleteObject(m_hFont); }
}

bool C_CARD_TRASH_DIALOG::Open(HINSTANCE _hInstance, HWND _hOwner)
{
	if (m_hWnd) { return(true); }
	WNDCLASSEXW Class{};
	Class.cbSize = sizeof(Class);
	Class.hInstance = _hInstance;
	Class.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
	Class.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
	Class.lpfnWndProc = &C_CARD_TRASH_DIALOG::window_procedure;
	Class.lpszClassName = DIALOG_CLASS;
	if (!::RegisterClassExW(&Class) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) { return(false); }
	m_hOwner = _hOwner;
	if (!::CreateWindowExW(DIALOG_EX_STYLE, DIALOG_CLASS, L"카드 휴지통", DIALOG_STYLE,
		CW_USEDEFAULT, CW_USEDEFAULT, 100, 100, _hOwner, nullptr, _hInstance, this)) { return(false); }
	m_nDpi = ::GetDpiForWindow(m_hWnd);

	const auto make = [this, _hInstance](const wchar_t* _pszClass, const wchar_t* _pszText, DWORD _nStyle,
		DWORD _nExStyle, int _nId)
	{
		return(::CreateWindowExW(_nExStyle, _pszClass, _pszText, WS_CHILD | WS_VISIBLE | _nStyle,
			0, 0, 1, 1, m_hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(_nId)), _hInstance, nullptr));
	};
	m_hLabel = make(L"STATIC", L"완전 삭제는 보존 기간이 지난 카드만 가능하며 되돌릴 수 없습니다.",
		SS_NOPREFIX, 0, -1);
	m_hList = make(L"LISTBOX", L"", WS_TABSTOP | WS_VSCROLL | WS_HSCROLL | LBS_NOINTEGRALHEIGHT,
		WS_EX_CLIENTEDGE, IDC_LIST);
	m_hRestore = make(L"BUTTON", L"복구", WS_TABSTOP | BS_DEFPUSHBUTTON, 0, IDC_RESTORE);
	m_hPurge = make(L"BUTTON", L"완전 삭제…", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_PURGE);
	m_hClose = make(L"BUTTON", L"닫기", WS_TABSTOP | BS_PUSHBUTTON, 0, IDCANCEL);
	if (!m_hLabel || !m_hList || !m_hRestore || !m_hPurge || !m_hClose)
	{
		this->Close();
		return(false);
	}
	this->apply_font_();
	for (const S_CARD_TRASH_ITEM& Item : m_Items)
	{
		::SendMessageW(m_hList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(Item.sText.c_str()));
	}
	// 원본 목록은 초점을 받으면 첫 항목이 현재 항목이다.
	if (!m_Items.empty()) { ::SendMessageW(m_hList, LB_SETCURSEL, 0, 0); }
	const HDC hDc = ::GetDC(m_hList);
	const HGDIOBJ hOld = ::SelectObject(hDc, m_hFont ? m_hFont : ::GetStockObject(DEFAULT_GUI_FONT));
	LONG nExtent = 0;
	for (const S_CARD_TRASH_ITEM& Item : m_Items)
	{
		SIZE Size{};
		::GetTextExtentPoint32W(hDc, Item.sText.c_str(), static_cast<int>(Item.sText.size()), &Size);
		nExtent = (std::max)(nExtent, Size.cx);
	}
	::SelectObject(hDc, hOld);
	::ReleaseDC(m_hList, hDc);
	::SendMessageW(m_hList, LB_SETHORIZONTALEXTENT,
		static_cast<WPARAM>(nExtent + ::MulDiv(8, static_cast<int>(m_nDpi), USER_DEFAULT_SCREEN_DPI)), 0);

	RECT Frame{ 0, 0, ::MulDiv(CLIENT_WIDTH_DIP, static_cast<int>(m_nDpi), USER_DEFAULT_SCREEN_DPI),
		::MulDiv(CLIENT_HEIGHT_DIP, static_cast<int>(m_nDpi), USER_DEFAULT_SCREEN_DPI) };
	::AdjustWindowRectExForDpi(&Frame, DIALOG_STYLE, FALSE, DIALOG_EX_STYLE, m_nDpi);
	const int nWidth = Frame.right - Frame.left;
	const int nHeight = Frame.bottom - Frame.top;
	// 원본 QDialog 처럼 소유 창 가운데에 두되 작업 영역 밖으로 내보내지 않는다.
	RECT Base{};
	MONITORINFO Monitor{ sizeof(Monitor) };
	const bool bOwner = _hOwner && !::IsIconic(_hOwner) && ::GetWindowRect(_hOwner, &Base);
	if (::GetMonitorInfoW(::MonitorFromWindow(bOwner ? _hOwner : m_hWnd, MONITOR_DEFAULTTONEAREST), &Monitor))
	{
		if (!bOwner) { Base = Monitor.rcWork; }
		const int nLeft = (std::max)(static_cast<int>(Monitor.rcWork.left), (std::min)(
			static_cast<int>(Base.left + (Base.right - Base.left - nWidth) / 2),
			static_cast<int>(Monitor.rcWork.right) - nWidth));
		const int nTop = (std::max)(static_cast<int>(Monitor.rcWork.top), (std::min)(
			static_cast<int>(Base.top + (Base.bottom - Base.top - nHeight) / 2),
			static_cast<int>(Monitor.rcWork.bottom) - nHeight));
		::SetWindowPos(m_hWnd, nullptr, nLeft, nTop, nWidth, nHeight, SWP_NOZORDER | SWP_NOACTIVATE);
	}
	this->layout_();
	::ShowWindow(m_hWnd, SW_SHOW);
	::SetFocus(m_hList);
	return(true);
}

void C_CARD_TRASH_DIALOG::RunModal(HINSTANCE _hInstance, HWND _hOwner)
{
	if (!this->Open(_hInstance, _hOwner)) { return; }
	const bool bWasEnabled = _hOwner && ::IsWindowEnabled(_hOwner);
	m_bModal = bWasEnabled;
	if (bWasEnabled) { ::EnableWindow(_hOwner, FALSE); }
	std::optional<C_THREAD_MODAL_GUARD> Guard(std::in_place, m_hWnd);
	MSG Message{};
	while (m_hWnd)
	{
		const BOOL nResult = ::GetMessageW(&Message, nullptr, 0, 0);
		if (nResult <= 0)
		{
			if (nResult == 0) { ::PostQuitMessage(static_cast<int>(Message.wParam)); }
			break;
		}
		if (!::IsDialogMessageW(m_hWnd, &Message))
		{
			::TranslateMessage(&Message);
			::DispatchMessageW(&Message);
		}
	}
	Guard.reset();
	this->Close();
	if (bWasEnabled && ::IsWindow(_hOwner)) { ::EnableWindow(_hOwner, TRUE); }
}

void C_CARD_TRASH_DIALOG::Close()
{
	if (!m_hWnd) { return; }
	// 창을 없애기 전에 소유 창을 되살려야 활성화가 다른 프로그램으로 넘어가지 않는다.
	if (m_bModal && ::IsWindow(m_hOwner)) { ::EnableWindow(m_hOwner, TRUE); }
	m_bModal = false;
	::DestroyWindow(m_hWnd);
}

void C_CARD_TRASH_DIALOG::act_(const Action& _Action)
{
	const LRESULT nIndex = ::SendMessageW(m_hList, LB_GETCURSEL, 0, 0);
	if (nIndex < 0 || static_cast<std::size_t>(nIndex) >= m_Items.size() || !_Action) { return; }
	const std::string sCardId = m_Items[static_cast<std::size_t>(nIndex)].sCardId;
	_Action(*this, sCardId);
}

void C_CARD_TRASH_DIALOG::layout_()
{
	if (!m_hClose) { return; }
	const auto scale = [this](int _nDip)
	{ return(::MulDiv(_nDip, static_cast<int>(m_nDpi), USER_DEFAULT_SCREEN_DPI)); };
	RECT Client{};
	::GetClientRect(m_hWnd, &Client);
	const int nMargin = scale(MARGIN_DIP);
	const int nWidth = (std::max)(1, static_cast<int>(Client.right) - 2 * nMargin);
	const int nButton = scale(BUTTON_DIP);
	const int nButtonWidth = scale(BUTTON_WIDTH_DIP);
	const int nButtonTop = static_cast<int>(Client.bottom) - nMargin - nButton;
	const int nListTop = nMargin + scale(LABEL_DIP) + scale(GAP_DIP);
	::MoveWindow(m_hLabel, nMargin, nMargin, nWidth, scale(LABEL_DIP), TRUE);
	::MoveWindow(m_hList, nMargin, nListTop, nWidth,
		(std::max)(1, nButtonTop - scale(GAP_DIP) - nListTop), TRUE);
	::MoveWindow(m_hRestore, nMargin, nButtonTop, nButtonWidth, nButton, TRUE);
	::MoveWindow(m_hPurge, nMargin + nButtonWidth + scale(GAP_DIP), nButtonTop, nButtonWidth, nButton, TRUE);
	::MoveWindow(m_hClose, static_cast<int>(Client.right) - nMargin - nButtonWidth, nButtonTop,
		nButtonWidth, nButton, TRUE);
}

void C_CARD_TRASH_DIALOG::apply_font_()
{
	NONCLIENTMETRICSW Metrics{};
	Metrics.cbSize = sizeof(Metrics);
	if (::SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(Metrics), &Metrics, 0, m_nDpi) == FALSE)
	{
		return;
	}
	const HFONT hPrevious = m_hFont;
	m_hFont = ::CreateFontIndirectW(&Metrics.lfMessageFont);
	for (const HWND hControl : { m_hLabel, m_hList, m_hRestore, m_hPurge, m_hClose })
	{
		::SendMessageW(hControl, WM_SETFONT, reinterpret_cast<WPARAM>(m_hFont), TRUE);
	}
	if (hPrevious) { ::DeleteObject(hPrevious); }
}

LRESULT CALLBACK C_CARD_TRASH_DIALOG::window_procedure(HWND _hWnd, UINT _uMessage, WPARAM _wParam,
	LPARAM _lParam)
{
	auto* pDialog = reinterpret_cast<C_CARD_TRASH_DIALOG*>(::GetWindowLongPtrW(_hWnd, GWLP_USERDATA));
	if (_uMessage == WM_NCCREATE)
	{
		pDialog = static_cast<C_CARD_TRASH_DIALOG*>(
			reinterpret_cast<const CREATESTRUCTW*>(_lParam)->lpCreateParams);
		pDialog->m_hWnd = _hWnd;
		::SetWindowLongPtrW(_hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pDialog));
	}
	if (!pDialog) { return(::DefWindowProcW(_hWnd, _uMessage, _wParam, _lParam)); }
	switch (_uMessage)
	{
	case WM_SIZE:
		pDialog->layout_();
		return(0);
	case WM_CLOSE:
		pDialog->Close();
		return(0);
	case DM_GETDEFID:
	{
		// 원본 autoDefault: 단추에 초점이 있으면 그 단추, 아니면 '복구' 가 Enter 를 받는다.
		const HWND hFocus = ::GetFocus();
		const int nId = hFocus == pDialog->m_hPurge ? IDC_PURGE :
			hFocus == pDialog->m_hClose ? IDCANCEL : IDC_RESTORE;
		return(MAKELRESULT(nId, DC_HASDEFID));
	}
	case WM_COMMAND:
		if (HIWORD(_wParam) == BN_CLICKED)
		{
			if (LOWORD(_wParam) == IDC_RESTORE) { pDialog->act_(pDialog->m_Restore); }
			else if (LOWORD(_wParam) == IDC_PURGE) { pDialog->act_(pDialog->m_Purge); }
			else if (LOWORD(_wParam) == IDCANCEL) { pDialog->Close(); }
		}
		return(0);
	case WM_SETFOCUS:
		if (pDialog->m_hList) { ::SetFocus(pDialog->m_hList); }
		return(0);
	case WM_DPICHANGED:
	{
		pDialog->m_nDpi = HIWORD(_wParam);
		const auto* pRect = reinterpret_cast<const RECT*>(_lParam);
		::SetWindowPos(_hWnd, nullptr, pRect->left, pRect->top, pRect->right - pRect->left,
			pRect->bottom - pRect->top, SWP_NOZORDER | SWP_NOACTIVATE);
		pDialog->apply_font_();
		pDialog->layout_();
		return(0);
	}
	case WM_NCDESTROY:
		::SetWindowLongPtrW(_hWnd, GWLP_USERDATA, 0);
		pDialog->m_hWnd = nullptr;
		pDialog->m_hLabel = nullptr;
		pDialog->m_hList = nullptr;
		pDialog->m_hRestore = nullptr;
		pDialog->m_hPurge = nullptr;
		pDialog->m_hClose = nullptr;
		break;
	default:
		break;
	}
	return(::DefWindowProcW(_hWnd, _uMessage, _wParam, _lParam));
}
