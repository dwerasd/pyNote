#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// windows.h 의 CreateEvent 매크로가 repositories.h 의 멤버 이름을 바꾸기 전에 걷는다
// (CDocumentPage.cpp 와 같은 순서 계약).
#ifdef CreateEvent
#undef CreateEvent
#endif

#include "pynote/core/application/search_result_plan.h"

#include "CSearchDialog.h"

#include "Resource.h"

#include <commctrl.h>
#include <imm.h>

#include <algorithm>

#pragma comment(lib, "comctl32")
#pragma comment(lib, "imm32")

namespace
{
	namespace app = pynote::core::application;

	constexpr wchar_t SEARCH_CLASS[] = L"NoteExSearchDialog";
	constexpr wchar_t PROMPT[] = L"검색어를 입력하세요.";
	constexpr wchar_t PLACEHOLDER[] = L"문서 제목 또는 카드 본문 검색";

	// 논리 좌표(96 DPI).
	constexpr int CLIENT_WIDTH = 680;
	constexpr int CLIENT_HEIGHT = 480;
	constexpr int MARGIN = 11;
	constexpr int SPACING = 6;
	constexpr int QUERY_HEIGHT = 24;
	constexpr int LABEL_HEIGHT = 18;
	constexpr int CLEAR_WIDTH = 18;
	constexpr int COLUMN_WIDTH = 100;

	constexpr int ID_CLEAR = 2301;
	constexpr int ID_LABEL = 2302;
	constexpr int ID_RESULTS = 2303;
	constexpr UINT_PTR CHILD_SUBCLASS_ID = 1;

	std::wstring window_text(HWND _hWnd)
	{
		const int nLength = ::GetWindowTextLengthW(_hWnd);
		if (nLength <= 0) { return(std::wstring()); }
		std::wstring sText(static_cast<std::size_t>(nLength) + 1, L'\0');
		sText.resize(static_cast<std::size_t>(::GetWindowTextW(_hWnd, sText.data(), nLength + 1)));
		return(sText);
	}

	std::wstring to_wide(const std::string& _sText)
	{
		if (_sText.empty()) { return(std::wstring()); }
		const int nSize = static_cast<int>(_sText.size());
		const int nLength = ::MultiByteToWideChar(CP_UTF8, 0, _sText.data(), nSize, nullptr, 0);
		std::wstring sResult(static_cast<std::size_t>(nLength), L'\0');
		::MultiByteToWideChar(CP_UTF8, 0, _sText.data(), nSize, sResult.data(), nLength);
		return(sResult);
	}

	std::string to_utf8(std::wstring_view _sText)
	{
		if (_sText.empty()) { return(std::string()); }
		const int nSize = static_cast<int>(_sText.size());
		const int nLength = ::WideCharToMultiByte(CP_UTF8, 0, _sText.data(), nSize,
			nullptr, 0, nullptr, nullptr);
		std::string sResult(static_cast<std::size_t>(nLength), '\0');
		::WideCharToMultiByte(CP_UTF8, 0, _sText.data(), nSize, sResult.data(), nLength, nullptr, nullptr);
		return(sResult);
	}

	std::wstring read_composition(HWND _hWnd)
	{
		std::wstring sResult;
		const HIMC hContext = ::ImmGetContext(_hWnd);
		if (!hContext) { return(sResult); }
		const LONG nBytes = ::ImmGetCompositionStringW(hContext, GCS_COMPSTR, nullptr, 0);
		if (nBytes > 0)
		{
			sResult.resize(static_cast<std::size_t>(nBytes) / sizeof(wchar_t));
			::ImmGetCompositionStringW(hContext, GCS_COMPSTR, sResult.data(), static_cast<DWORD>(nBytes));
		}
		::ImmReleaseContext(_hWnd, hContext);
		return(sResult);
	}

	// 원본 QDialog 는 수식키 없는 Esc 에만 닫힌다(실측).
	bool plain_key()
	{
		return(::GetKeyState(VK_SHIFT) >= 0 && ::GetKeyState(VK_CONTROL) >= 0 && ::GetKeyState(VK_MENU) >= 0);
	}

	void set_column_width(HWND _hList, int _nColumn, int _nWidth)
	{
		::SendMessageW(_hList, LVM_SETCOLUMNWIDTH, static_cast<WPARAM>(_nColumn), MAKELPARAM(_nWidth, 0));
	}

	int column_width(HWND _hList, int _nColumn)
	{
		return(static_cast<int>(::SendMessageW(_hList, LVM_GETCOLUMNWIDTH,
			static_cast<WPARAM>(_nColumn), 0)));
	}
}

namespace pynote::shell
{
	std::wstring CommittedQueryText(
		const std::wstring& _sText, std::size_t _nCaret, const std::wstring& _sComposition)
	{
		const std::size_t nLength = _sComposition.size();
		if (nLength == 0 || nLength > _sText.size()) { return(_sText); }
		const std::size_t nCaret = (std::min)(_nCaret, _sText.size());
		// 캐럿 직전(끼워 넣은 조합)을 먼저, 그다음 직후(캐럿이 조합 앞에 남는 입력기)를 본다.
		if (nCaret >= nLength && _sText.compare(nCaret - nLength, nLength, _sComposition) == 0)
		{
			return(_sText.substr(0, nCaret - nLength) + _sText.substr(nCaret));
		}
		if (_sText.compare(nCaret, nLength, _sComposition) == 0)
		{
			return(_sText.substr(0, nCaret) + _sText.substr(nCaret + nLength));
		}
		return(_sText);
	}
}

C_SEARCH_DIALOG::~C_SEARCH_DIALOG() { this->Destroy(); }

bool C_SEARCH_DIALOG::Initialize(HINSTANCE _hInstance)
{
	if (m_hWnd) { return(true); }
	INITCOMMONCONTROLSEX Controls{ sizeof(Controls), ICC_LISTVIEW_CLASSES };
	::InitCommonControlsEx(&Controls);
	WNDCLASSEXW Class{};
	Class.cbSize = sizeof(Class);
	Class.hInstance = _hInstance;
	Class.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
	Class.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
	Class.lpfnWndProc = &C_SEARCH_DIALOG::WindowProcedure;
	Class.lpszClassName = SEARCH_CLASS;
	if (!::RegisterClassExW(&Class) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) { return(false); }
	if (!::CreateWindowExW(0, SEARCH_CLASS, L"문서와 카드 검색",
		WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_CLIPCHILDREN,
		CW_USEDEFAULT, CW_USEDEFAULT, CLIENT_WIDTH, CLIENT_HEIGHT, nullptr, nullptr, _hInstance, this))
	{
		return(false);
	}
	m_nDpi = ::GetDpiForWindow(m_hWnd);
	if (!this->create_children_(_hInstance)) { this->Destroy(); return(false); }
	RECT Frame{ 0, 0, this->scale_(CLIENT_WIDTH), this->scale_(CLIENT_HEIGHT) };
	::AdjustWindowRectExForDpi(&Frame, static_cast<DWORD>(::GetWindowLongW(m_hWnd, GWL_STYLE)), FALSE,
		static_cast<DWORD>(::GetWindowLongW(m_hWnd, GWL_EXSTYLE)), m_nDpi);
	::SetWindowPos(m_hWnd, nullptr, 0, 0, Frame.right - Frame.left, Frame.bottom - Frame.top,
		SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	this->layout_();
	return(true);
}

void C_SEARCH_DIALOG::SetPorts(pynote::shell::S_SEARCH_DIALOG_PORTS _Ports)
{
	m_Ports = std::move(_Ports);
}

void C_SEARCH_DIALOG::Show(HWND _hOwner)
{
	if (!m_hWnd) { return; }
	::SetWindowLongPtrW(m_hWnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(_hOwner));
	// 원본 QDialog 는 숨었다 다시 뜰 때마다 부모 가운데에 둔다 - 사용자가 옮겼어도 그렇다(실측).
	if (!::IsWindowVisible(m_hWnd)) { this->center_over_(_hOwner); }
	::ShowWindow(m_hWnd, SW_SHOWNORMAL);
	::SetForegroundWindow(m_hWnd);
	::SetFocus(m_hQuery);
	::SendMessageW(m_hQuery, EM_SETSEL, 0, -1);
}

void C_SEARCH_DIALOG::Hide() { if (m_hWnd) { ::ShowWindow(m_hWnd, SW_HIDE); } }

void C_SEARCH_DIALOG::Destroy()
{
	if (m_hWnd) { ::DestroyWindow(m_hWnd); }
	m_hWnd = nullptr;
	m_hQuery = nullptr;
}

bool C_SEARCH_DIALOG::IsVisible() const noexcept
{
	return(m_hWnd && ::IsWindowVisible(m_hWnd));
}

void C_SEARCH_DIALOG::Search(std::wstring_view _sQuery)
{
	if (!m_hWnd) { return; }
	::SendMessageW(m_hResults, LVM_DELETEALLITEMS, 0, 0);
	m_Targets.clear();
	const auto report = [this](const std::string& _sMessage) {
		if (m_Ports.ReportError) { m_Ports.ReportError(_sMessage); }
	};
	const std::string sQuery = to_utf8(_sQuery);
	app::S_SEARCH_RESULT_PLAN Plan;
	if (m_Ports.Planner) { Plan = m_Ports.Planner->Plan(sQuery); }
	else if (!sQuery.empty())
	{
		report(reinterpret_cast<const char*>(u8"검색 서비스가 결속되지 않았습니다."));
		return;
	}
	// 원본은 저장소 예외가 나면 표를 비운 채 안내 글을 그대로 둔다.
	if (!Plan.Succeeded())
	{
		report(std::string(reinterpret_cast<const char*>(u8"검색하지 못했습니다: 오류 ")) +
			std::to_string(static_cast<int>(Plan.eError)) + "/" +
			std::to_string(static_cast<int>(Plan.eSourceResult)));
		return;
	}
	if (Plan.eState == app::E_SEARCH_RESULT_STATE::NeedsQuery)
	{
		::SetWindowTextW(m_hLabel, PROMPT);
		return;
	}
	m_Targets.reserve(Plan.Rows.size());
	::SendMessageW(m_hResults, WM_SETREDRAW, FALSE, 0);
	for (const auto& Row : Plan.Rows)
	{
		const std::wstring sKind = Row.eKind == app::E_SEARCH_RESULT_ROW_KIND::DocumentTitle ?
			L"문서 제목" : L"카드 본문";
		// CEILING: 목록 컨트롤은 한 칸에 260자까지만 그린다 - 더 긴 제목이 문제가 되면 owner-draw 로 바꾼다.
		const std::wstring sTitle = to_wide(Row.sDocumentTitle);
		const std::wstring sMatch = to_wide(Row.sMatchText);
		LVITEMW Item{};
		Item.mask = LVIF_TEXT;
		Item.iItem = static_cast<int>(m_Targets.size());
		Item.pszText = const_cast<LPWSTR>(sKind.c_str());
		::SendMessageW(m_hResults, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&Item));
		Item.iSubItem = 1;
		Item.pszText = const_cast<LPWSTR>(sTitle.c_str());
		::SendMessageW(m_hResults, LVM_SETITEMTEXTW, static_cast<WPARAM>(Item.iItem),
			reinterpret_cast<LPARAM>(&Item));
		Item.iSubItem = 2;
		Item.pszText = const_cast<LPWSTR>(sMatch.c_str());
		::SendMessageW(m_hResults, LVM_SETITEMTEXTW, static_cast<WPARAM>(Item.iItem),
			reinterpret_cast<LPARAM>(&Item));
		m_Targets.push_back(S_TARGET{ Row.sDocumentId, Row.sCardId });
	}
	::SendMessageW(m_hResults, WM_SETREDRAW, TRUE, 0);
	::SetWindowTextW(m_hLabel, (std::to_wstring(m_Targets.size()) + L"개 결과").c_str());
	this->resize_columns_();
	::InvalidateRect(m_hResults, nullptr, TRUE);
}

void C_SEARCH_DIALOG::ActivateRow(int _nRow)
{
	if (_nRow < 0 || static_cast<std::size_t>(_nRow) >= m_Targets.size()) { return; }
	// 콜백이 창을 다시 채우거나 없앨 수 있으므로 사본을 넘긴다.
	const S_TARGET Target = m_Targets[static_cast<std::size_t>(_nRow)];
	const auto Activate = m_Ports.Activate;
	this->Hide();
	if (Activate) { Activate(Target.sDocumentId, Target.sCardId); }
}

int C_SEARCH_DIALOG::scale_(int _nLogical) const noexcept
{
	return(::MulDiv(_nLogical, static_cast<int>(m_nDpi), USER_DEFAULT_SCREEN_DPI));
}

bool C_SEARCH_DIALOG::create_children_(HINSTANCE _hInstance)
{
	const auto make = [_hInstance](const wchar_t* _pszClass, const wchar_t* _pszText, DWORD _nStyle,
		DWORD _nExStyle, HWND _hParent, int _nId) {
		return(::CreateWindowExW(_nExStyle, _pszClass, _pszText, WS_CHILD | _nStyle, 0, 0, 10, 10,
			_hParent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(_nId)), _hInstance, nullptr));
	};
	m_hQuery = make(L"EDIT", L"", WS_VISIBLE | WS_TABSTOP | WS_CLIPCHILDREN | ES_AUTOHSCROLL,
		WS_EX_CLIENTEDGE, m_hWnd, IDC_SEARCH_QUERY);
	if (!m_hQuery) { return(false); }
	// SS_NOTIFY 가 없는 STATIC 은 마우스를 통과시켜 입력 칸 클릭을 막지 않는다.
	m_hPlaceholder = make(L"STATIC", PLACEHOLDER, WS_VISIBLE | SS_LEFT | SS_NOPREFIX, 0, m_hQuery, 0);
	m_hClear = make(L"BUTTON", L"×", BS_PUSHBUTTON | BS_FLAT, 0, m_hQuery, ID_CLEAR);
	m_hLabel = make(L"STATIC", PROMPT, WS_VISIBLE | SS_LEFT | SS_NOPREFIX, 0, m_hWnd, ID_LABEL);
	m_hResults = make(WC_LISTVIEWW, L"", WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL |
		LVS_SHOWSELALWAYS | LVS_NOSORTHEADER, WS_EX_CLIENTEDGE, m_hWnd, ID_RESULTS);
	if (!m_hPlaceholder || !m_hClear || !m_hLabel || !m_hResults) { return(false); }
	::SendMessageW(m_hResults, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
		LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
	const wchar_t* Headers[] = { L"종류", L"문서", L"일치 내용" };
	for (int nColumn = 0; nColumn < 3; ++nColumn)
	{
		LVCOLUMNW Column{};
		Column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
		Column.cx = this->scale_(COLUMN_WIDTH);
		Column.iSubItem = nColumn;
		Column.pszText = const_cast<LPWSTR>(Headers[nColumn]);
		::SendMessageW(m_hResults, LVM_INSERTCOLUMNW, static_cast<WPARAM>(nColumn),
			reinterpret_cast<LPARAM>(&Column));
	}
	::SetWindowSubclass(m_hQuery, &C_SEARCH_DIALOG::QuerySubclass, CHILD_SUBCLASS_ID,
		reinterpret_cast<DWORD_PTR>(this));
	::SetWindowSubclass(m_hResults, &C_SEARCH_DIALOG::ResultsSubclass, CHILD_SUBCLASS_ID,
		reinterpret_cast<DWORD_PTR>(this));
	::SendMessageW(m_hQuery, EM_SETLIMITTEXT, 32767, 0);
	this->apply_font_();
	return(true);
}

void C_SEARCH_DIALOG::apply_font_()
{
	NONCLIENTMETRICSW Metrics{};
	Metrics.cbSize = sizeof(Metrics);
	if (!::SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(Metrics), &Metrics, 0, m_nDpi))
	{
		return;
	}
	const HFONT hFont = ::CreateFontIndirectW(&Metrics.lfMessageFont);
	if (!hFont) { return; }
	for (const HWND hChild : { m_hQuery, m_hPlaceholder, m_hClear, m_hLabel, m_hResults })
	{
		::SendMessageW(hChild, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
	}
	if (m_hFont) { ::DeleteObject(m_hFont); }
	m_hFont = hFont;
	// WM_SETFONT 가 여백을 되돌리므로 그 뒤에 지우기 단추 자리를 비운다.
	::SendMessageW(m_hQuery, EM_SETMARGINS, EC_RIGHTMARGIN, MAKELPARAM(0, this->scale_(CLEAR_WIDTH)));
	this->layout_query_children_();
}

void C_SEARCH_DIALOG::layout_query_children_()
{
	if (!m_hQuery || !m_hClear || !m_hPlaceholder) { return; }
	RECT Client{};
	::GetClientRect(m_hQuery, &Client);
	const int nClear = this->scale_(CLEAR_WIDTH);
	// 안내 글은 캐럿 오른쪽에서 시작해야 캐럿이 가려지지 않는다.
	const int nLeft = LOWORD(::SendMessageW(m_hQuery, EM_GETMARGINS, 0, 0)) + this->scale_(3);
	::MoveWindow(m_hClear, Client.right - nClear, 0, nClear, Client.bottom, TRUE);
	::MoveWindow(m_hPlaceholder, nLeft, 0, (std::max)(0, static_cast<int>(Client.right) - nLeft - nClear),
		Client.bottom, TRUE);
}

void C_SEARCH_DIALOG::layout_()
{
	if (!m_hWnd || !m_hResults) { return; }
	RECT Client{};
	::GetClientRect(m_hWnd, &Client);
	const int nMargin = this->scale_(MARGIN);
	const int nSpacing = this->scale_(SPACING);
	const int nWidth = (std::max)(0, static_cast<int>(Client.right) - 2 * nMargin);
	const int nQuery = this->scale_(QUERY_HEIGHT);
	const int nLabel = this->scale_(LABEL_HEIGHT);
	const int nLabelTop = nMargin + nQuery + nSpacing;
	const int nListTop = nLabelTop + nLabel + nSpacing;
	::MoveWindow(m_hQuery, nMargin, nMargin, nWidth, nQuery, TRUE);
	::MoveWindow(m_hLabel, nMargin, nLabelTop, nWidth, nLabel, TRUE);
	::MoveWindow(m_hResults, nMargin, nListTop, nWidth,
		(std::max)(0, static_cast<int>(Client.bottom) - nMargin - nListTop), TRUE);
	this->layout_query_children_();
	this->stretch_last_column_();
}

void C_SEARCH_DIALOG::resize_columns_()
{
	// 원본 resizeColumnToContents: 머리글과 내용 가운데 넓은 쪽.
	for (int nColumn = 0; nColumn < 2; ++nColumn)
	{
		set_column_width(m_hResults, nColumn, LVSCW_AUTOSIZE);
		const int nContent = column_width(m_hResults, nColumn);
		set_column_width(m_hResults, nColumn, LVSCW_AUTOSIZE_USEHEADER);
		set_column_width(m_hResults, nColumn, (std::max)(nContent, column_width(m_hResults, nColumn)));
	}
	set_column_width(m_hResults, 2, LVSCW_AUTOSIZE);
	m_nMatchContentWidth = column_width(m_hResults, 2);
	this->stretch_last_column_();
}

void C_SEARCH_DIALOG::stretch_last_column_()
{
	if (!m_hResults) { return; }
	// 원본 머리글은 마지막 열을 남은 폭까지 늘리고, 내용이 더 넓으면 내용 폭을 지킨다.
	RECT Client{};
	::GetClientRect(m_hResults, &Client);
	const int nRemaining = static_cast<int>(Client.right) -
		column_width(m_hResults, 0) - column_width(m_hResults, 1);
	set_column_width(m_hResults, 2,
		(std::max)({ nRemaining, m_nMatchContentWidth, this->scale_(COLUMN_WIDTH) / 2 }));
}

void C_SEARCH_DIALOG::center_over_(HWND _hOwner)
{
	RECT Window{};
	RECT Base{};
	::GetWindowRect(m_hWnd, &Window);
	const bool bOwner = _hOwner && !::IsIconic(_hOwner) && ::GetWindowRect(_hOwner, &Base);
	MONITORINFO Monitor{};
	Monitor.cbSize = sizeof(Monitor);
	if (!::GetMonitorInfoW(::MonitorFromWindow(bOwner ? _hOwner : m_hWnd, MONITOR_DEFAULTTONEAREST), &Monitor))
	{
		return;
	}
	if (!bOwner) { Base = Monitor.rcWork; }
	const int nWidth = Window.right - Window.left;
	const int nHeight = Window.bottom - Window.top;
	int nX = Base.left + (Base.right - Base.left - nWidth) / 2;
	int nY = Base.top + (Base.bottom - Base.top - nHeight) / 2;
	nX = (std::max)(static_cast<int>(Monitor.rcWork.left),
		(std::min)(nX, static_cast<int>(Monitor.rcWork.right) - nWidth));
	nY = (std::max)(static_cast<int>(Monitor.rcWork.top),
		(std::min)(nY, static_cast<int>(Monitor.rcWork.bottom) - nHeight));
	::SetWindowPos(m_hWnd, nullptr, nX, nY, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

std::wstring C_SEARCH_DIALOG::committed_text_() const
{
	DWORD nCaret = 0;
	::SendMessageW(m_hQuery, EM_GETSEL, 0, reinterpret_cast<LPARAM>(&nCaret));
	return(pynote::shell::CommittedQueryText(window_text(m_hQuery), nCaret,
		m_Ports.ReadComposition ? m_Ports.ReadComposition(m_hQuery) : read_composition(m_hQuery)));
}

void C_SEARCH_DIALOG::on_query_changed_()
{
	// 안내 글과 지우기 단추는 조합 중인 글자도 본문으로 본다.
	const bool bEmpty = ::GetWindowTextLengthW(m_hQuery) == 0;
	::ShowWindow(m_hPlaceholder, bEmpty ? SW_SHOWNA : SW_HIDE);
	::ShowWindow(m_hClear, bEmpty ? SW_HIDE : SW_SHOWNA);
	// IME 메시지 도중에는 본문과 조합 문자열이 어긋날 수 있어 처리가 끝난 뒤에 본다.
	if (m_bInImeMessage) { return; }
	const std::wstring sCommitted = this->committed_text_();
	if (sCommitted == m_sLastQuery) { return; }
	m_sLastQuery = sCommitted;
	this->Search(sCommitted);
}

LRESULT CALLBACK C_SEARCH_DIALOG::QuerySubclass(HWND _hWnd, UINT _uMessage, WPARAM _wParam,
	LPARAM _lParam, UINT_PTR _nSubclassId, DWORD_PTR _nReference)
{
	auto* pDialog = reinterpret_cast<C_SEARCH_DIALOG*>(_nReference);
	switch (_uMessage)
	{
	case WM_KEYDOWN:
		if (_wParam == VK_ESCAPE) { if (plain_key()) { pDialog->Hide(); } return(0); }
		if (_wParam == VK_TAB) { ::SetFocus(pDialog->m_hResults); return(0); }
		if (_wParam == VK_RETURN) { return(0); }
		break;
	case WM_CHAR:
		if (_wParam == 1) { ::SendMessageW(_hWnd, EM_SETSEL, 0, -1); return(0); }
		// Tab·Enter·Esc 는 경고음만 내고, Ctrl+Backspace 의 0x7F 는 본문에 섞인다.
		if (_wParam == L'\t' || _wParam == L'\r' || _wParam == 0x1b || _wParam == 0x7f) { return(0); }
		break;
	case WM_IME_STARTCOMPOSITION:
	case WM_IME_COMPOSITION:
	case WM_IME_ENDCOMPOSITION:
	{
		const bool bOuter = pDialog->m_bInImeMessage;
		pDialog->m_bInImeMessage = true;
		const LRESULT nResult = ::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam);
		pDialog->m_bInImeMessage = bOuter;
		if (!bOuter) { pDialog->on_query_changed_(); }
		return(nResult);
	}
	case WM_COMMAND:
		if (LOWORD(_wParam) == ID_CLEAR && HIWORD(_wParam) == BN_CLICKED)
		{
			::SetFocus(_hWnd);
			::SetWindowTextW(_hWnd, L"");
			return(0);
		}
		break;
	case WM_CTLCOLORSTATIC:
		if (reinterpret_cast<HWND>(_lParam) == pDialog->m_hPlaceholder)
		{
			const HDC hDc = reinterpret_cast<HDC>(_wParam);
			::SetTextColor(hDc, ::GetSysColor(COLOR_GRAYTEXT));
			::SetBkColor(hDc, ::GetSysColor(COLOR_WINDOW));
			return(reinterpret_cast<LRESULT>(::GetSysColorBrush(COLOR_WINDOW)));
		}
		break;
	case WM_NCDESTROY:
		::RemoveWindowSubclass(_hWnd, &C_SEARCH_DIALOG::QuerySubclass, _nSubclassId);
		break;
	default:
		break;
	}
	return(::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam));
}

LRESULT CALLBACK C_SEARCH_DIALOG::ResultsSubclass(HWND _hWnd, UINT _uMessage, WPARAM _wParam,
	LPARAM _lParam, UINT_PTR _nSubclassId, DWORD_PTR _nReference)
{
	auto* pDialog = reinterpret_cast<C_SEARCH_DIALOG*>(_nReference);
	switch (_uMessage)
	{
	case WM_SETFOCUS:
	{
		const LRESULT nResult = ::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam);
		// 원본 트리는 초점을 받으면 첫 행이 현재 항목이라 바로 Enter 로 열 수 있다.
		if (::SendMessageW(_hWnd, LVM_GETITEMCOUNT, 0, 0) > 0 &&
			::SendMessageW(_hWnd, LVM_GETNEXTITEM, static_cast<WPARAM>(-1), LVNI_FOCUSED) < 0)
		{
			LVITEMW Item{};
			Item.stateMask = LVIS_FOCUSED;
			Item.state = LVIS_FOCUSED;
			::SendMessageW(_hWnd, LVM_SETITEMSTATE, 0, reinterpret_cast<LPARAM>(&Item));
		}
		return(nResult);
	}
	case WM_KEYDOWN:
		if (_wParam == VK_ESCAPE) { if (plain_key()) { pDialog->Hide(); } return(0); }
		if (_wParam == VK_TAB)
		{
			::SetFocus(pDialog->m_hQuery);
			::SendMessageW(pDialog->m_hQuery, EM_SETSEL, 0, -1);
			return(0);
		}
		if (_wParam == VK_RETURN)
		{
			pDialog->ActivateRow(static_cast<int>(::SendMessageW(_hWnd, LVM_GETNEXTITEM,
				static_cast<WPARAM>(-1), LVNI_FOCUSED)));
			return(0);
		}
		break;
	case WM_CHAR:
		if (_wParam == L'\t' || _wParam == L'\r' || _wParam == 0x1b) { return(0); }
		break;
	case WM_NCDESTROY:
		::RemoveWindowSubclass(_hWnd, &C_SEARCH_DIALOG::ResultsSubclass, _nSubclassId);
		break;
	default:
		break;
	}
	return(::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam));
}

LRESULT CALLBACK C_SEARCH_DIALOG::WindowProcedure(HWND _hWnd, UINT _uMessage, WPARAM _wParam, LPARAM _lParam)
{
	auto* pDialog = reinterpret_cast<C_SEARCH_DIALOG*>(::GetWindowLongPtrW(_hWnd, GWLP_USERDATA));
	if (_uMessage == WM_NCCREATE)
	{
		const auto* pCreate = reinterpret_cast<const CREATESTRUCTW*>(_lParam);
		pDialog = static_cast<C_SEARCH_DIALOG*>(pCreate->lpCreateParams);
		pDialog->m_hWnd = _hWnd;
		::SetWindowLongPtrW(_hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pDialog));
	}
	return(pDialog ? pDialog->handle_message_(_uMessage, _wParam, _lParam) :
		::DefWindowProcW(_hWnd, _uMessage, _wParam, _lParam));
}

LRESULT C_SEARCH_DIALOG::handle_message_(UINT _uMessage, WPARAM _wParam, LPARAM _lParam)
{
	const HWND hWindow = m_hWnd;
	switch (_uMessage)
	{
	case WM_CLOSE:
		this->Hide();
		return(0);
	case WM_COMMAND:
		if (m_hQuery && reinterpret_cast<HWND>(_lParam) == m_hQuery && HIWORD(_wParam) == EN_CHANGE)
		{
			this->on_query_changed_();
			return(0);
		}
		break;
	case WM_NOTIFY:
	{
		const auto* pHeader = reinterpret_cast<const NMHDR*>(_lParam);
		if (pHeader->hwndFrom == m_hResults && pHeader->code == NM_DBLCLK)
		{
			this->ActivateRow(reinterpret_cast<const NMITEMACTIVATE*>(_lParam)->iItem);
			return(0);
		}
		break;
	}
	case WM_ACTIVATE:
		if (LOWORD(_wParam) == WA_INACTIVE)
		{
			const HWND hFocus = ::GetFocus();
			if (hFocus && ::IsChild(m_hWnd, hFocus)) { m_hLastFocus = hFocus; }
		}
		break;
	case WM_SETFOCUS:
		if (m_hQuery) { ::SetFocus(m_hLastFocus ? m_hLastFocus : m_hQuery); }
		return(0);
	case WM_SIZE:
		this->layout_();
		return(0);
	case WM_DPICHANGED:
	{
		m_nDpi = HIWORD(_wParam);
		this->apply_font_();
		const RECT* pSuggested = reinterpret_cast<const RECT*>(_lParam);
		::SetWindowPos(m_hWnd, nullptr, pSuggested->left, pSuggested->top,
			pSuggested->right - pSuggested->left, pSuggested->bottom - pSuggested->top,
			SWP_NOZORDER | SWP_NOACTIVATE);
		this->layout_();
		// 열 폭은 픽셀이라 새 글꼴로 다시 잰다. 아직 검색한 적이 없으면 처음 폭만 새 배율로 옮긴다.
		if (m_nMatchContentWidth > 0) { this->resize_columns_(); }
		else
		{
			set_column_width(m_hResults, 0, this->scale_(COLUMN_WIDTH));
			set_column_width(m_hResults, 1, this->scale_(COLUMN_WIDTH));
			this->stretch_last_column_();
		}
		return(0);
	}
	case WM_NCDESTROY:
		::SetWindowLongPtrW(m_hWnd, GWLP_USERDATA, 0);
		m_hWnd = nullptr;
		m_hQuery = nullptr;
		m_hPlaceholder = nullptr;
		m_hClear = nullptr;
		m_hLabel = nullptr;
		m_hResults = nullptr;
		m_hLastFocus = nullptr;
		m_Targets.clear();
		m_sLastQuery.clear();
		m_nMatchContentWidth = 0;
		if (m_hFont) { ::DeleteObject(m_hFont); m_hFont = nullptr; }
		break;
	default:
		break;
	}
	return(::DefWindowProcW(hWindow, _uMessage, _wParam, _lParam));
}
