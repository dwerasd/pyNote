#include "CDocumentListDialog.h"

// windows.h 의 CreateEvent 매크로가 core 헤더의 멤버 이름을 바꾸기 전에 걷는다.
#ifdef CreateEvent
#undef CreateEvent
#endif

#include "pynote/core/application/purge_service.h"
#include "pynote/core/storage/database.h"

#include <commctrl.h>

#include <algorithm>

namespace
{
	namespace app = pynote::core::application;
	namespace shell = pynote::shell;

	constexpr wchar_t DIALOG_CLASS[] = L"NoteExDocumentListDialog";
	constexpr DWORD DIALOG_STYLE = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_CLIPCHILDREN;
	constexpr DWORD DIALOG_EX_STYLE = WS_EX_CONTROLPARENT;
	// 원본 Qt 배치 실측(96 DPI): 첫 클라이언트 314x359, 대화상자 여백 11, 간격 6.
	constexpr int CLIENT_WIDTH_DIP = 314;
	constexpr int CLIENT_HEIGHT_DIP = 359;
	constexpr int MINIMUM_HEIGHT_DIP = 260;
	constexpr int MARGIN_DIP = 11;
	constexpr int GAP_DIP = 6;
	constexpr int BUTTON_DIP = 23;
	constexpr UINT_PTR BUTTON_SUBCLASS_ID = 1;
}

pynote::shell::E_DOCUMENT_PURGE_FLOW pynote::shell::RunDocumentPurge(HWND _hOwner,
	const std::string& _sDocumentId, const S_DOCUMENT_PURGE_CONTEXT& _Context)
{
	const std::string sDocumentId = _sDocumentId; // 모달 동안 호출자의 문자열이 바뀌어도 유지한다.
	const auto log = [&_Context](const std::wstring& _sText) { if (_Context.Log) { _Context.Log(_sText); } };
	if (!_Context.pDatabase || !_Context.pService) { return(E_DOCUMENT_PURGE_FLOW::Failed); }
	if (!_Context.Prompts.ConfirmDefaultNo || !_Context.Prompts.ConfirmDefaultNo(_hOwner,
		L"비가역 문서 완전 삭제", L"문서의 카드·초안·리비전·이력을 모두 물리 삭제합니다. 계속할까요?"))
	{
		return(E_DOCUMENT_PURGE_FLOW::Declined);
	}
	if (!_Context.Prompts.InputText) { return(E_DOCUMENT_PURGE_FLOW::Declined); }
	const std::optional<std::wstring> sTyped = _Context.Prompts.InputText(_hOwner, L"문서 완전 삭제 재확인",
		L"되돌릴 수 없습니다. PURGE를 입력하세요.", std::wstring{});
	if (!sTyped || *sTyped != L"PURGE") { return(E_DOCUMENT_PURGE_FLOW::Declined); }
	if (_Context.DestructivePreflight && !_Context.DestructivePreflight(sDocumentId))
	{
		return(E_DOCUMENT_PURGE_FLOW::Blocked);
	}
	const std::optional<std::int64_t> nDays = _Context.RetentionDays ? _Context.RetentionDays() : std::nullopt;
	if (!nDays)
	{
		log(L"휴지통 보존 기간 설정을 읽지 못해 문서를 삭제하지 않았습니다.");
		return(E_DOCUMENT_PURGE_FLOW::Failed);
	}
	app::S_PURGE_RESULT Result;
	const app::E_PURGE_RESULT eResult = _Context.pService->PurgeDocument(sDocumentId, *nDays, &Result);
	if (eResult != app::E_PURGE_RESULT::Ok)
	{
		std::wstring sError = DecodeErrorText(_Context.pDatabase->LastError());
		// 파이썬 str(KeyError) 는 문안을 작은따옴표로 감싼다.
		if (eResult == app::E_PURGE_RESULT::NotFound) { sError = L"'" + sError + L"'"; }
		log(L"문서 purge에 실패했습니다: " + sError);
		if (_Context.Prompts.Message)
		{
			_Context.Prompts.Message(_hOwner, E_DOCUMENT_MESSAGE::Critical, L"문서 완전 삭제 실패", sError);
		}
		return(E_DOCUMENT_PURGE_FLOW::Failed);
	}
	if (_Context.Purged) { _Context.Purged(sDocumentId); }
	return(E_DOCUMENT_PURGE_FLOW::Purged);
}

C_DOCUMENT_LIST_DIALOG::~C_DOCUMENT_LIST_DIALOG() { this->Destroy(); }

bool C_DOCUMENT_LIST_DIALOG::Initialize(HINSTANCE _hInstance, HWND _hOwner,
	const shell::S_DOCUMENT_NAVIGATOR_CONTEXT& _Context, const shell::S_DOCUMENT_LIST_EVENTS& _Events)
{
	if (m_hWnd) { return(true); }
	WNDCLASSEXW Class{};
	Class.cbSize = sizeof(Class);
	Class.hInstance = _hInstance;
	Class.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
	Class.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
	Class.lpfnWndProc = &C_DOCUMENT_LIST_DIALOG::window_procedure;
	Class.lpszClassName = DIALOG_CLASS;
	if (!::RegisterClassExW(&Class) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) { return(false); }
	m_Events = _Events;
	m_hOwner = _hOwner;
	m_bPlaced = false;
	// 내비게이터는 자기 창의 DPI 를 쓰므로 소유 창의 모니터에 만들고 같은 값으로 크기를 잡는다.
	MONITORINFO Monitor{ sizeof(Monitor) };
	const bool bMonitor =
		::GetMonitorInfoW(::MonitorFromWindow(_hOwner, MONITOR_DEFAULTTOPRIMARY), &Monitor) != FALSE;
	m_nDpi = USER_DEFAULT_SCREEN_DPI;
	if (!::CreateWindowExW(DIALOG_EX_STYLE, DIALOG_CLASS, L"문서 목록", DIALOG_STYLE,
		bMonitor ? Monitor.rcWork.left : 0, bMonitor ? Monitor.rcWork.top : 0, 100, 100,
		_hOwner, nullptr, _hInstance, this)) { return(false); }
	if (const UINT nDpi = ::GetDpiForWindow(m_hWnd)) { m_nDpi = nDpi; }

	shell::S_DOCUMENT_NAVIGATOR_EVENTS Events;
	// 원본 다섯 신호 중 documents_changed 는 대화상자가 내보내지 않는다.
	Events.OpenRequested = [this](const std::string& _sId)
	{ if (m_Events.DocumentOpenRequested) { m_Events.DocumentOpenRequested(_sId); } };
	Events.Created = [this](const std::string& _sId)
	{ if (m_Events.DocumentCreated) { m_Events.DocumentCreated(_sId); } };
	Events.PurgeRequested = [this](const std::string& _sId)
	{ if (m_Events.DocumentPurgeRequested) { m_Events.DocumentPurgeRequested(_sId); } };
	Events.StateChanged = [this](const std::string& _sId)
	{ if (m_Events.DocumentStateChanged) { m_Events.DocumentStateChanged(_sId); } };
	shell::S_DOCUMENT_NAVIGATOR_HOST Host;
	Host.Key = [this](HWND _hFrom, UINT _nKey) { this->on_key_(_hFrom, _nKey); };
	Host.Focus = [this](HWND _hFocused) { this->on_focus_(_hFocused); };
	if (!m_Navigator.Initialize(_hInstance, m_hWnd, _Context, Events, Host))
	{
		this->Destroy();
		return(false);
	}
	m_hOpenNew = ::CreateWindowExW(0, L"BUTTON", L"새 창에서 열기", WS_CHILD | WS_VISIBLE | WS_TABSTOP |
		BS_PUSHBUTTON, 0, 0, 10, 10, m_hWnd,
		reinterpret_cast<HMENU>(static_cast<UINT_PTR>(shell::IDC_DOCUMENT_LIST_OPEN_NEW)), _hInstance, nullptr);
	if (!m_hOpenNew || !::SetWindowSubclass(m_hOpenNew, &C_DOCUMENT_LIST_DIALOG::button_procedure,
		BUTTON_SUBCLASS_ID, reinterpret_cast<DWORD_PTR>(this)))
	{
		this->Destroy();
		return(false);
	}
	this->apply_font_();
	RECT Window{ 0, 0, ::MulDiv(CLIENT_WIDTH_DIP, static_cast<int>(m_nDpi), USER_DEFAULT_SCREEN_DPI),
		::MulDiv(CLIENT_HEIGHT_DIP, static_cast<int>(m_nDpi), USER_DEFAULT_SCREEN_DPI) };
	::AdjustWindowRectExForDpi(&Window, DIALOG_STYLE, FALSE, DIALOG_EX_STYLE, m_nDpi);
	::SetWindowPos(m_hWnd, nullptr, 0, 0, Window.right - Window.left, Window.bottom - Window.top,
		SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	this->layout_();
	this->set_default_(m_Navigator.ControlHwnd(shell::IDC_NAVIGATOR_NEW));
	return(true);
}

void C_DOCUMENT_LIST_DIALOG::Destroy()
{
	if (m_hWnd) { ::DestroyWindow(m_hWnd); }
}

void C_DOCUMENT_LIST_DIALOG::Open()
{
	if (!m_hWnd) { return; }
	m_Navigator.Refresh();
	if (!m_bPlaced) { this->place_first_(); }
	::ShowWindow(m_hWnd, SW_SHOW);
	::SetForegroundWindow(m_hWnd);
	::SetActiveWindow(m_hWnd);
	::SetFocus(m_hFocus && ::IsWindowVisible(m_hFocus) ? m_hFocus : m_Navigator.SearchHwnd());
}

void C_DOCUMENT_LIST_DIALOG::Hide()
{
	if (m_hWnd) { ::ShowWindow(m_hWnd, SW_HIDE); }
}

bool C_DOCUMENT_LIST_DIALOG::IsVisible() const noexcept
{
	return(m_hWnd && (::GetWindowLongPtrW(m_hWnd, GWL_STYLE) & WS_VISIBLE) != 0);
}

void C_DOCUMENT_LIST_DIALOG::Refresh() { m_Navigator.Refresh(); }

void C_DOCUMENT_LIST_DIALOG::ApplyDisplaySettings(const std::wstring& _sTimeFormat, const std::wstring& _sTimeZone)
{
	m_Navigator.ApplyDisplaySettings(_sTimeFormat, _sTimeZone);
}

void C_DOCUMENT_LIST_DIALOG::RequestOpenInNewWindow()
{
	const std::optional<std::string> sDocumentId = m_Navigator.CurrentDocumentId();
	if (sDocumentId && m_Events.OpenInNewWindowRequested) { m_Events.OpenInNewWindowRequested(*sDocumentId); }
}

bool C_DOCUMENT_LIST_DIALOG::is_push_button_(HWND _hWnd) const
{
	if (!_hWnd) { return(false); }
	if (_hWnd == m_hOpenNew) { return(true); }
	const int nId = ::GetDlgCtrlID(_hWnd);
	return(nId >= static_cast<int>(shell::IDC_NAVIGATOR_NEW) && nId <= static_cast<int>(shell::IDC_NAVIGATOR_PURGE));
}

// QDialog::keyPressEvent 의 대응이다.
void C_DOCUMENT_LIST_DIALOG::on_key_(HWND _hFrom, UINT _nKey)
{
	const bool bControl = ::GetKeyState(VK_CONTROL) < 0;
	const bool bShift = ::GetKeyState(VK_SHIFT) < 0;
	// QDialog 는 조합 키가 없는 Escape 만 닫기로 본다.
	if (_nKey == VK_ESCAPE)
	{
		if (!bControl && !bShift && ::GetKeyState(VK_MENU) >= 0) { this->Hide(); }
		return;
	}
	// QWidget 은 Ctrl 이 눌린 Tab 으로 초점을 옮기지 않는다.
	if (_nKey == VK_TAB)
	{
		if (!bControl) { this->move_focus_(_hFrom, bShift); }
		return;
	}
	if (this->is_push_button_(_hFrom))
	{
		if (_hFrom == m_hOpenNew) { this->RequestOpenInNewWindow(); }
		else { m_Navigator.InvokeButton(_hFrom); }
		return;
	}
	if (_hFrom == m_Navigator.ListHwnd()) { m_Navigator.ActivateCurrent(); }
	// 원본은 목록·검색·보기에서 누른 Enter 가 대화상자까지 올라가 기본 단추를 누른다.
	// 열기 처리가 창을 숨겼으면 단추가 보이지 않으므로 누르지 않는다. QDialog 는 조합 키가 눌린
	// Enter 로는 기본 단추를 누르지 않는다.
	if (!bControl && !bShift && this->IsVisible()) { m_Navigator.InvokeButton(m_hDefault); }
}

void C_DOCUMENT_LIST_DIALOG::on_focus_(HWND _hFocused)
{
	m_hFocus = _hFocused;
	// autoDefault: 초점이 단추에 있으면 그 단추가, 아니면 '새 문서' 가 기본 단추다.
	this->set_default_(this->is_push_button_(_hFocused) ?
		_hFocused : m_Navigator.ControlHwnd(shell::IDC_NAVIGATOR_NEW));
}

void C_DOCUMENT_LIST_DIALOG::set_default_(HWND _hButton)
{
	if (!_hButton) { return; }
	if (m_hDefault && m_hDefault != _hButton) { ::SendMessageW(m_hDefault, BM_SETSTYLE, BS_PUSHBUTTON, TRUE); }
	m_hDefault = _hButton;
	::SendMessageW(m_hDefault, BM_SETSTYLE, BS_DEFPUSHBUTTON, TRUE);
}

void C_DOCUMENT_LIST_DIALOG::move_focus_(HWND _hFrom, bool _bBackward)
{
	std::vector<HWND> Stops = m_Navigator.TabStops();
	Stops.push_back(m_hOpenNew);
	const auto found = std::find(Stops.begin(), Stops.end(), _hFrom);
	const std::size_t nCount = Stops.size();
	std::size_t nIndex = found == Stops.end() ? 0 : static_cast<std::size_t>(found - Stops.begin());
	if (found != Stops.end()) { nIndex = (nIndex + (_bBackward ? nCount - 1 : 1)) % nCount; }
	const HWND hTarget = Stops[nIndex];
	::SetFocus(hTarget);
	// QLineEdit 은 Tab 으로 초점을 받으면 전체를 선택한다.
	if (hTarget == m_Navigator.SearchHwnd()) { ::SendMessageW(hTarget, EM_SETSEL, 0, -1); }
}

void C_DOCUMENT_LIST_DIALOG::layout_()
{
	if (!m_hWnd || !m_hOpenNew || !m_Navigator.Hwnd()) { return; }
	const auto scale = [this](int _nDip)
	{ return(::MulDiv(_nDip, static_cast<int>(m_nDpi), USER_DEFAULT_SCREEN_DPI)); };
	RECT Client{};
	::GetClientRect(m_hWnd, &Client);
	const int nMargin = scale(MARGIN_DIP);
	const int nButton = scale(BUTTON_DIP);
	const int nWidth = (std::max)(1, static_cast<int>(Client.right) - 2 * nMargin);
	const int nButtonTop = static_cast<int>(Client.bottom) - nMargin - nButton;
	::MoveWindow(m_Navigator.Hwnd(), nMargin, nMargin, nWidth,
		(std::max)(1, nButtonTop - scale(GAP_DIP) - nMargin), TRUE);
	::MoveWindow(m_hOpenNew, nMargin, nButtonTop, nWidth, nButton, TRUE);
}

void C_DOCUMENT_LIST_DIALOG::apply_font_()
{
	NONCLIENTMETRICSW Metrics{};
	Metrics.cbSize = sizeof(Metrics);
	if (::SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(Metrics), &Metrics, 0, m_nDpi) == FALSE)
	{
		return;
	}
	const HFONT hPrevious = m_hFont;
	m_hFont = ::CreateFontIndirectW(&Metrics.lfMessageFont);
	::SendMessageW(m_hOpenNew, WM_SETFONT, reinterpret_cast<WPARAM>(m_hFont), TRUE);
	if (hPrevious) { ::DeleteObject(hPrevious); }
}

// QDialog 는 처음 보일 때 부모 창 가운데에 놓이고 그 뒤에는 자리를 지킨다.
void C_DOCUMENT_LIST_DIALOG::place_first_()
{
	m_bPlaced = true;
	RECT Dialog{};
	::GetWindowRect(m_hWnd, &Dialog);
	MONITORINFO Monitor{ sizeof(Monitor) };
	if (!::GetMonitorInfoW(::MonitorFromWindow(m_hOwner ? m_hOwner : m_hWnd, MONITOR_DEFAULTTONEAREST), &Monitor))
	{
		return;
	}
	RECT Base = Monitor.rcWork;
	if (m_hOwner && !::IsIconic(m_hOwner)) { ::GetWindowRect(m_hOwner, &Base); }
	const LONG nWidth = Dialog.right - Dialog.left;
	const LONG nHeight = Dialog.bottom - Dialog.top;
	LONG nLeft = Base.left + (Base.right - Base.left - nWidth) / 2;
	LONG nTop = Base.top + (Base.bottom - Base.top - nHeight) / 2;
	nLeft = (std::max)(Monitor.rcWork.left, (std::min)(nLeft, Monitor.rcWork.right - nWidth));
	nTop = (std::max)(Monitor.rcWork.top, (std::min)(nTop, Monitor.rcWork.bottom - nHeight));
	::SetWindowPos(m_hWnd, nullptr, nLeft, nTop, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

LRESULT CALLBACK C_DOCUMENT_LIST_DIALOG::button_procedure(HWND _hWnd, UINT _uMessage, WPARAM _wParam,
	LPARAM _lParam, UINT_PTR _nId, DWORD_PTR _nReference)
{
	auto* pDialog = reinterpret_cast<C_DOCUMENT_LIST_DIALOG*>(_nReference);
	if (_uMessage == WM_NCDESTROY)
	{
		::RemoveWindowSubclass(_hWnd, &C_DOCUMENT_LIST_DIALOG::button_procedure, _nId);
		return(::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam));
	}
	if (_uMessage == WM_GETDLGCODE)
	{
		return(::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam) | DLGC_WANTALLKEYS);
	}
	if (_uMessage == WM_KEYDOWN && (_wParam == VK_RETURN || _wParam == VK_ESCAPE || _wParam == VK_TAB))
	{
		pDialog->on_key_(_hWnd, static_cast<UINT>(_wParam));
		return(0);
	}
	if (_uMessage == WM_CHAR && (_wParam == L'\r' || _wParam == VK_ESCAPE || _wParam == L'\t')) { return(0); }
	const LRESULT nResult = ::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam);
	if (_uMessage == WM_SETFOCUS) { pDialog->on_focus_(_hWnd); }
	return(nResult);
}

LRESULT CALLBACK C_DOCUMENT_LIST_DIALOG::window_procedure(HWND _hWnd, UINT _uMessage, WPARAM _wParam,
	LPARAM _lParam)
{
	auto* pDialog = reinterpret_cast<C_DOCUMENT_LIST_DIALOG*>(::GetWindowLongPtrW(_hWnd, GWLP_USERDATA));
	if (_uMessage == WM_NCCREATE)
	{
		const auto* pCreate = reinterpret_cast<const CREATESTRUCTW*>(_lParam);
		pDialog = static_cast<C_DOCUMENT_LIST_DIALOG*>(pCreate->lpCreateParams);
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
		pDialog->Hide();
		return(0);
	case WM_COMMAND:
		if (reinterpret_cast<HWND>(_lParam) == pDialog->m_hOpenNew && HIWORD(_wParam) == BN_CLICKED)
		{
			pDialog->RequestOpenInNewWindow();
		}
		return(0);
	case WM_SETFOCUS:
	{
		const HWND hTarget = pDialog->m_hFocus && ::IsWindowVisible(pDialog->m_hFocus) ?
			pDialog->m_hFocus : pDialog->m_Navigator.SearchHwnd();
		if (hTarget) { ::SetFocus(hTarget); }
		return(0);
	}
	case WM_GETMINMAXINFO:
	{
		auto* pInfo = reinterpret_cast<MINMAXINFO*>(_lParam);
		const auto scale = [pDialog](int _nDip)
		{ return(::MulDiv(_nDip, static_cast<int>(pDialog->m_nDpi), USER_DEFAULT_SCREEN_DPI)); };
		RECT Window{ 0, 0, pDialog->m_Navigator.MinimumWidthPx() + 2 * scale(MARGIN_DIP), scale(MINIMUM_HEIGHT_DIP) };
		::AdjustWindowRectExForDpi(&Window, DIALOG_STYLE, FALSE, DIALOG_EX_STYLE, pDialog->m_nDpi);
		pInfo->ptMinTrackSize.x = Window.right - Window.left;
		pInfo->ptMinTrackSize.y = Window.bottom - Window.top;
		return(0);
	}
	case WM_DPICHANGED:
	{
		pDialog->m_nDpi = HIWORD(_wParam);
		const auto* pRect = reinterpret_cast<const RECT*>(_lParam);
		::SetWindowPos(_hWnd, nullptr, pRect->left, pRect->top, pRect->right - pRect->left,
			pRect->bottom - pRect->top, SWP_NOZORDER | SWP_NOACTIVATE);
		pDialog->m_Navigator.UpdateDpi();
		pDialog->apply_font_();
		pDialog->layout_();
		return(0);
	}
	case WM_NCDESTROY:
		::SetWindowLongPtrW(_hWnd, GWLP_USERDATA, 0);
		if (pDialog->m_hFont) { ::DeleteObject(pDialog->m_hFont); }
		pDialog->m_hFont = nullptr;
		pDialog->m_hWnd = nullptr;
		pDialog->m_hOpenNew = nullptr;
		pDialog->m_hFocus = nullptr;
		pDialog->m_hDefault = nullptr;
		break;
	default:
		break;
	}
	return(::DefWindowProcW(_hWnd, _uMessage, _wParam, _lParam));
}
