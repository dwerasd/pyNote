#include "CFindBar.h"

#include "CTextEditor.h"

#include <algorithm>
#include <utility>

#pragma comment(lib, "comctl32")

namespace
{
	constexpr int FIND_BAR_HEIGHT_DIP = 26;
	constexpr int FIND_BAR_SPACING_DIP = 6;
	// CEILING: 막대가 좁으면 입력은 이 폭에서 멈추고 오른쪽 단추가 잘린다. 늘리려면 두 줄 배치다.
	constexpr int FIND_BAR_INPUT_MINIMUM_DIP = 40;
	constexpr UINT_PTR FIND_BAR_SUBCLASS_ID = 1;

	std::wstring window_string(HWND _hWnd)
	{
		std::wstring sText(static_cast<std::size_t>(::GetWindowTextLengthW(_hWnd)) + 1, L'\0');
		sText.resize(static_cast<std::size_t>(::GetWindowTextW(_hWnd, sText.data(), static_cast<int>(sText.size()))));
		return(sText);
	}

	bool is_shown(HWND _hWnd) noexcept
	{
		return((::GetWindowLongPtrW(_hWnd, GWL_STYLE) & WS_VISIBLE) != 0);
	}

	// 원본 QChar::isSpace 와 QTextEngine::atWordSeparator('_' 를 뺀 ASCII 문장부호)다.
	bool is_space(wchar_t _ch) noexcept
	{
		return(_ch == L' ' || (_ch >= L'\t' && _ch <= L'\r') || _ch == 0x85 || _ch == 0xA0 || _ch == 0x1680
			|| (_ch >= 0x2000 && _ch <= 0x200A) || _ch == 0x2028 || _ch == 0x2029 || _ch == 0x202F
			|| _ch == 0x205F || _ch == 0x3000);
	}

	bool is_separator(wchar_t _ch) noexcept
	{
		const bool bAlnum = (_ch >= L'0' && _ch <= L'9') || (_ch >= L'A' && _ch <= L'Z') || (_ch >= L'a' && _ch <= L'z');
		return(_ch > 0x20 && _ch < 0x7F && _ch != L'_' && !bAlnum);
	}

	// 원본 QLineEdit 의 Ctrl+Backspace·Ctrl+Delete(QTextLayout SkipWords 경계). 선택이 있으면 선택만 지운다.
	void delete_word(HWND _hEdit, bool _bForward)
	{
		DWORD nStart = 0;
		DWORD nEnd = 0;
		::SendMessageW(_hEdit, EM_GETSEL, reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd));
		if (nStart == nEnd)
		{
			const std::wstring sText = window_string(_hEdit);
			const auto is_word = [&sText](std::size_t _nAt) { return(!is_space(sText[_nAt]) && !is_separator(sText[_nAt])); };
			std::size_t nAt = nStart;
			if (_bForward)
			{
				if (nAt < sText.size() && is_separator(sText[nAt]))
				{
					while (nAt < sText.size() && is_separator(sText[nAt])) { ++nAt; }
				}
				else
				{
					while (nAt < sText.size() && is_word(nAt)) { ++nAt; }
				}
				while (nAt < sText.size() && is_space(sText[nAt])) { ++nAt; }
				nEnd = static_cast<DWORD>(nAt);
			}
			else
			{
				while (nAt > 0 && is_space(sText[nAt - 1])) { --nAt; }
				if (nAt > 0 && is_separator(sText[nAt - 1]))
				{
					while (nAt > 0 && is_separator(sText[nAt - 1])) { --nAt; }
				}
				else
				{
					while (nAt > 0 && is_word(nAt - 1)) { --nAt; }
				}
				nStart = static_cast<DWORD>(nAt);
			}
			if (nStart == nEnd) { return; }
			::SendMessageW(_hEdit, EM_SETSEL, nStart, nEnd);
		}
		::SendMessageW(_hEdit, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L""));
	}

	// 한 줄 EDIT 은 붙여 넣는 글을 첫 줄바꿈에서 자른다. 원본 QLineEdit 는 줄바꿈째 담는다.
	// 줄바꿈이 없으면 false 다(기본 처리에 맡긴다).
	bool paste_lines(HWND _hEdit)
	{
		if (!::IsClipboardFormatAvailable(CF_UNICODETEXT)) { return(false); }
		// 다른 프로세스가 클립보드를 잠깐 잡고 있으면 기본 처리가 첫 줄만 넣으므로 편집기처럼 다시 연다.
		bool bOpen = false;
		for (int i = 0; i < 5 && !bOpen; ++i)
		{
			bOpen = ::OpenClipboard(_hEdit) != FALSE;
			if (!bOpen) { ::Sleep(10); }
		}
		if (!bOpen) { return(false); }
		std::wstring sText;
		if (const HANDLE hData = ::GetClipboardData(CF_UNICODETEXT))
		{
			if (const auto* pText = static_cast<const wchar_t*>(::GlobalLock(hData)))
			{
				sText = pText;
				::GlobalUnlock(hData);
			}
		}
		::CloseClipboard();
		if (sText.find_first_of(L"\r\n") == std::wstring::npos) { return(false); }
		::SendMessageW(_hEdit, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(sText.c_str()));
		return(true);
	}
}

C_FIND_BAR::~C_FIND_BAR()
{
	if (this->m_hWnd && this->IsWindow()) { this->DestroyWindow(); }
	if (m_hFont) { ::DeleteObject(m_hFont); }
}

bool C_FIND_BAR::Init(HWND _hParent, C_TEXT_EDITOR& _Editor, UINT _nFindId, UINT _nReplaceId)
{
	// 정리한 페이지를 다시 열면 같은 객체에 창을 새로 만든다.
	if (this->m_hWnd && this->IsWindow()) { this->DestroyWindow(); }
	this->m_hWnd = nullptr;
	m_pEditor = &_Editor;
	m_bReplaceMode = false;
	m_hBeforeClose = nullptr;
	m_nFontDpi = 0;
	// 옛 핸들이 남으면 새 창의 첫 크기 통지가 사라진 컨트롤에 글꼴을 주고 끝난다.
	m_hFind = m_hReplace = m_hFindHint = m_hReplaceHint = m_hCase = m_hPrevious = m_hNext = m_hReplaceButton
		= m_hReplaceAll = m_hClose = nullptr;
	RECT Frame{ 0, 0, 1, 1 };
	if (!this->Create(_hParent, Frame, nullptr, WS_CHILD | WS_CLIPCHILDREN)) { return(false); }

	const HINSTANCE hInstance = reinterpret_cast<HINSTANCE>(::GetWindowLongPtrW(_hParent, GWLP_HINSTANCE));
	const auto create = [this, hInstance](DWORD _nExStyle, const wchar_t* _pClass, const wchar_t* _pText,
		DWORD _nStyle, UINT _nId)
	{
		const HWND hControl = ::CreateWindowExW(_nExStyle, _pClass, _pText, WS_CHILD | WS_TABSTOP | _nStyle,
			0, 0, 1, 1, this->m_hWnd, reinterpret_cast<HMENU>(static_cast<UINT_PTR>(_nId)), hInstance, nullptr);
		if (hControl)
		{
			::SetWindowSubclass(hControl, &C_FIND_BAR::ChildProc, FIND_BAR_SUBCLASS_ID,
				reinterpret_cast<DWORD_PTR>(this));
		}
		return(hControl);
	};
	m_hFind = create(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_VISIBLE | WS_CLIPCHILDREN | ES_AUTOHSCROLL, _nFindId);
	m_hReplace = create(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CLIPCHILDREN | ES_AUTOHSCROLL, _nReplaceId);
	m_hCase = create(0, L"BUTTON", L"대/소문자", WS_VISIBLE | BS_AUTOCHECKBOX, CONTROL_CASE);
	m_hPrevious = create(0, L"BUTTON", L"이전", WS_VISIBLE | BS_PUSHBUTTON, CONTROL_PREVIOUS);
	m_hNext = create(0, L"BUTTON", L"다음", WS_VISIBLE | BS_PUSHBUTTON, CONTROL_NEXT);
	m_hReplaceButton = create(0, L"BUTTON", L"바꾸기", WS_VISIBLE | BS_PUSHBUTTON, CONTROL_REPLACE);
	m_hReplaceAll = create(0, L"BUTTON", L"전체 바꾸기", WS_VISIBLE | BS_PUSHBUTTON, CONTROL_REPLACE_ALL);
	m_hClose = create(0, L"BUTTON", L"닫기", WS_VISIBLE | BS_PUSHBUTTON, CONTROL_CLOSE);
	if (!m_hFind || !m_hReplace || !m_hCase || !m_hPrevious || !m_hNext || !m_hReplaceButton
		|| !m_hReplaceAll || !m_hClose)
	{
		return(false);
	}
	// 안내 문구는 입력의 자식 STATIC 이다(comctl v6 매니페스트가 없어 EM_SETCUEBANNER 가 없다).
	// SS_NOTIFY 가 없어 클릭은 입력이 받는다.
	const auto hint = [hInstance](HWND _hEdit, const wchar_t* _pText)
	{
		return(::CreateWindowExW(0, L"STATIC", _pText, WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
			0, 0, 1, 1, _hEdit, nullptr, hInstance, nullptr));
	};
	m_hFindHint = hint(m_hFind, L"찾기");
	m_hReplaceHint = hint(m_hReplace, L"바꾸기");
	this->ensure_font_();

	_Editor.SetFindHandler([this](E_EDITOR_FIND_COMMAND _eCommand)
		{
			switch (_eCommand)
			{
			case E_EDITOR_FIND_COMMAND::Find: this->ShowFind(false); break;
			case E_EDITOR_FIND_COMMAND::Replace: this->ShowFind(true); break;
			case E_EDITOR_FIND_COMMAND::Next: this->FindNext(); break;
			case E_EDITOR_FIND_COMMAND::Previous: this->FindPrevious(); break;
			}
		});
	return(true);
}

void C_FIND_BAR::SetLayoutHandler(std::function<void()> _Handler)
{
	m_Layout = std::move(_Handler);
}

void C_FIND_BAR::ShowFind(bool _bReplace)
{
	if (!this->m_hWnd || !this->IsWindow()) { return; }
	m_bReplaceMode = _bReplace;
	::ShowWindow(m_hReplace, _bReplace ? SW_SHOW : SW_HIDE);
	this->ShowWindow(SW_SHOW);
	if (m_Layout) { m_Layout(); }
	this->arrange_();
	::SetFocus(m_hFind);
	::SendMessageW(m_hFind, EM_SETSEL, 0, -1);
}

bool C_FIND_BAR::FindNext()
{
	return(this->find_(false));
}

bool C_FIND_BAR::FindPrevious()
{
	return(this->find_(true));
}

bool C_FIND_BAR::IsShown() const
{
	return(this->m_hWnd && ::IsWindow(this->m_hWnd) && is_shown(this->m_hWnd));
}

int C_FIND_BAR::PreferredHeight() const
{
	const UINT nDpi = this->m_hWnd ? ::GetDpiForWindow(this->m_hWnd) : USER_DEFAULT_SCREEN_DPI;
	return(::MulDiv(FIND_BAR_HEIGHT_DIP, static_cast<int>(nDpi), USER_DEFAULT_SCREEN_DPI));
}

LRESULT C_FIND_BAR::OnSize(UINT, WPARAM, LPARAM, BOOL&)
{
	this->arrange_();
	return(0);
}

LRESULT C_FIND_BAR::OnCommand(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled)
{
	const UINT nId = LOWORD(_wParam);
	const UINT nCode = HIWORD(_wParam);
	if (nCode == EN_CHANGE)
	{
		this->update_hints_();
		return(0);
	}
	if (nCode != BN_CLICKED)
	{
		_bHandled = FALSE;
		return(0);
	}
	switch (nId)
	{
	case CONTROL_PREVIOUS: this->find_(true); break;
	case CONTROL_NEXT: this->find_(false); break;
	// 원본은 찾기 모드에서도 두 단추를 두고 숨은 바꾸기 입력의 글을 쓴다.
	case CONTROL_REPLACE:
		m_pEditor->ReplaceOne(window_string(m_hFind), window_string(m_hReplace), this->case_sensitive_());
		break;
	case CONTROL_REPLACE_ALL:
		m_pEditor->ReplaceAll(window_string(m_hFind), window_string(m_hReplace), this->case_sensitive_());
		break;
	case CONTROL_CLOSE: this->close_(); break;
	default: _bHandled = FALSE; break;
	}
	return(0);
}

LRESULT C_FIND_BAR::OnColorStatic(UINT, WPARAM _wParam, LPARAM, BOOL&)
{
	// 대/소문자 상자의 바탕을 막대 색에 맞춘다.
	::SetBkMode(reinterpret_cast<HDC>(_wParam), TRANSPARENT);
	return(reinterpret_cast<LRESULT>(::GetSysColorBrush(COLOR_BTNFACE)));
}

LRESULT C_FIND_BAR::OnDpiChangedAfterParent(UINT, WPARAM, LPARAM, BOOL&)
{
	this->arrange_();
	return(0);
}

LRESULT CALLBACK C_FIND_BAR::ChildProc(HWND _hWnd, UINT _nMessage, WPARAM _wParam, LPARAM _lParam,
	UINT_PTR _nSubclass, DWORD_PTR _nData)
{
	C_FIND_BAR& Bar = *reinterpret_cast<C_FIND_BAR*>(_nData);
	const bool bFind = _hWnd == Bar.m_hFind;
	const bool bEdit = bFind || _hWnd == Bar.m_hReplace;
	switch (_nMessage)
	{
	case WM_KEYDOWN:
	{
		const bool bControl = ::GetKeyState(VK_CONTROL) < 0;
		const bool bShift = ::GetKeyState(VK_SHIFT) < 0;
		const bool bAlt = ::GetKeyState(VK_MENU) < 0;
		if (_wParam == VK_TAB)
		{
			Bar.move_focus_(_hWnd, bShift);
			return(0);
		}
		if (_wParam == VK_F3 && !bControl && !bAlt)
		{
			Bar.find_(bShift);
			return(0);
		}
		// 원본은 찾기 입력의 Enter 만 "다음" 에 잇는다.
		if (_wParam == VK_RETURN && bEdit)
		{
			if (bFind) { Bar.find_(false); }
			return(0);
		}
		// 고전 EDIT 의 Ctrl+Backspace 는 아무것도 않고 Ctrl+Delete 는 끝까지 지운다.
		if (bEdit && bControl && !bAlt && (_wParam == VK_BACK || _wParam == VK_DELETE))
		{
			// 원본 QLineEdit 는 Ctrl+Shift+Delete 에 아무것도 하지 않는다.
			if (_wParam == VK_BACK || !bShift) { delete_word(_hWnd, _wParam == VK_DELETE); }
			return(0);
		}
		// 고전 EDIT 에는 Ctrl+A 가 없다. 원본 QLineEdit 는 전체 선택한다.
		if (_wParam == L'A' && bEdit && bControl && !bAlt)
		{
			::SendMessageW(_hWnd, EM_SETSEL, 0, -1);
			return(0);
		}
		break;
	}
	case WM_CHAR:
		// 위에서 처리한 키의 문자다. 그대로 두면 경고음이 나거나 글자(0x7F)가 들어간다.
		if (_wParam == VK_TAB || _wParam == VK_RETURN || (bEdit && (_wParam == 0x01 || _wParam == 0x7F))) { return(0); }
		break;
	case WM_PASTE:
		if (bEdit && paste_lines(_hWnd)) { return(0); }
		break;
	case WM_SETFOCUS:
		if (_hWnd == Bar.m_hClose) { Bar.m_hBeforeClose = reinterpret_cast<HWND>(_wParam); }
		break;
	case WM_IME_STARTCOMPOSITION:
		if (bEdit) { ::ShowWindow(bFind ? Bar.m_hFindHint : Bar.m_hReplaceHint, SW_HIDE); }
		break;
	case WM_IME_ENDCOMPOSITION:
		if (bEdit)
		{
			const LRESULT nResult = ::DefSubclassProc(_hWnd, _nMessage, _wParam, _lParam);
			Bar.update_hints_();
			return(nResult);
		}
		break;
	case WM_CTLCOLORSTATIC:
		if (bEdit)
		{
			const HDC hDc = reinterpret_cast<HDC>(_wParam);
			::SetTextColor(hDc, ::GetSysColor(COLOR_GRAYTEXT));
			::SetBkColor(hDc, ::GetSysColor(COLOR_WINDOW));
			return(reinterpret_cast<LRESULT>(::GetSysColorBrush(COLOR_WINDOW)));
		}
		break;
	case WM_NCDESTROY:
		::RemoveWindowSubclass(_hWnd, &C_FIND_BAR::ChildProc, _nSubclass);
		break;
	default:
		break;
	}
	return(::DefSubclassProc(_hWnd, _nMessage, _wParam, _lParam));
}

bool C_FIND_BAR::find_(bool _bBackwards)
{
	const std::wstring sText = window_string(m_hFind);
	if (sText.empty())
	{
		this->ShowFind(m_bReplaceMode);
		return(false);
	}
	return(m_pEditor->FindText(sText, _bBackwards, this->case_sensitive_()));
}

void C_FIND_BAR::close_()
{
	const HWND hBefore = std::exchange(m_hBeforeClose, nullptr);
	const HWND hFocus = ::GetFocus();
	if (hFocus && (hFocus == this->m_hWnd || this->IsChild(hFocus)))
	{
		// 막대 안에서 닫으면 편집면, 밖에서 누른 것이면 원래 창이다.
		const bool bOutside = hBefore && ::IsWindow(hBefore) && hBefore != this->m_hWnd
			&& !this->IsChild(hBefore) && ::IsWindowVisible(hBefore);
		::SetFocus(bOutside ? hBefore : m_pEditor->m_hWnd);
	}
	this->ShowWindow(SW_HIDE);
	if (m_Layout) { m_Layout(); }
}

bool C_FIND_BAR::case_sensitive_() const
{
	return(::SendMessageW(m_hCase, BM_GETCHECK, 0, 0) == BST_CHECKED);
}

void C_FIND_BAR::arrange_()
{
	if (!this->m_hWnd || !m_hClose) { return; }
	this->ensure_font_();
	RECT Client{};
	this->GetClientRect(&Client);
	const int nDpi = static_cast<int>(::GetDpiForWindow(this->m_hWnd));
	const auto scaled = [nDpi](int _nDip) { return(::MulDiv(_nDip, nDpi, USER_DEFAULT_SCREEN_DPI)); };

	const HDC hDc = this->GetDC();
	const HGDIOBJ hOld = ::SelectObject(hDc, m_hFont ? m_hFont : ::GetStockObject(DEFAULT_GUI_FONT));
	const auto text_width = [hDc](HWND _hControl)
	{
		const std::wstring sText = window_string(_hControl);
		SIZE Size{};
		::GetTextExtentPoint32W(hDc, sText.c_str(), static_cast<int>(sText.size()), &Size);
		return(static_cast<int>(Size.cx));
	};
	const HWND Fixed[] = { m_hCase, m_hPrevious, m_hNext, m_hReplaceButton, m_hReplaceAll, m_hClose };
	int Widths[6]{};
	int nFixed = 0;
	for (int i = 0; i < 6; ++i)
	{
		// 상자는 표시 칸과 틈, 단추는 양옆 여백을 더한다.
		Widths[i] = text_width(Fixed[i]) + scaled(i == 0 ? 20 : 16);
		nFixed += Widths[i];
	}
	TEXTMETRICW Metrics{};
	::GetTextMetricsW(hDc, &Metrics);
	::SelectObject(hDc, hOld);
	this->ReleaseDC(hDc);

	const int nSpacing = scaled(FIND_BAR_SPACING_DIP);
	const int nInputs = m_bReplaceMode ? 2 : 1;
	const int nRest = static_cast<int>(Client.right) - nFixed - nSpacing * (5 + nInputs);
	const int nInput = (std::max)(scaled(FIND_BAR_INPUT_MINIMUM_DIP), nRest / nInputs);
	const int nHeight = Client.bottom;
	int nLeft = 0;
	const auto place = [&nLeft, nHeight, nSpacing](HWND _hControl, int _nWidth)
	{
		::MoveWindow(_hControl, nLeft, 0, _nWidth, nHeight, TRUE);
		nLeft += _nWidth + nSpacing;
	};
	place(m_hFind, nInput);
	if (m_bReplaceMode) { place(m_hReplace, nInput); }
	for (int i = 0; i < 6; ++i) { place(Fixed[i], Widths[i]); }

	for (const auto& [hEdit, hHint] : { std::pair{ m_hFind, m_hFindHint }, std::pair{ m_hReplace, m_hReplaceHint } })
	{
		RECT Inner{};
		::GetClientRect(hEdit, &Inner);
		// 캐럿 자리를 비우고 놓는다.
		const int nX = scaled(4);
		::MoveWindow(hHint, nX, scaled(1), (std::max)(0, static_cast<int>(Inner.right) - nX),
			(std::min)(static_cast<int>(Metrics.tmHeight), static_cast<int>(Inner.bottom)), TRUE);
	}
}

void C_FIND_BAR::ensure_font_()
{
	const UINT nDpi = ::GetDpiForWindow(this->m_hWnd);
	if (m_hFont && m_nFontDpi == nDpi) { return; }
	NONCLIENTMETRICSW Metrics{};
	Metrics.cbSize = sizeof(Metrics);
	if (::SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(Metrics), &Metrics, 0, nDpi) == FALSE) { return; }
	const HFONT hFont = ::CreateFontIndirectW(&Metrics.lfMessageFont);
	if (!hFont) { return; }
	for (const HWND hControl : { m_hFind, m_hReplace, m_hFindHint, m_hReplaceHint, m_hCase, m_hPrevious,
		m_hNext, m_hReplaceButton, m_hReplaceAll, m_hClose })
	{
		if (hControl) { ::SendMessageW(hControl, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE); }
	}
	if (m_hFont) { ::DeleteObject(m_hFont); }
	m_hFont = hFont;
	m_nFontDpi = nDpi;
}

void C_FIND_BAR::update_hints_()
{
	::ShowWindow(m_hFindHint, ::GetWindowTextLengthW(m_hFind) == 0 ? SW_SHOW : SW_HIDE);
	::ShowWindow(m_hReplaceHint, ::GetWindowTextLengthW(m_hReplace) == 0 ? SW_SHOW : SW_HIDE);
}

void C_FIND_BAR::move_focus_(HWND _hFrom, bool _bBackwards)
{
	// CEILING: 탭 순서는 막대 안과 편집면까지다. 첫 입력의 Shift+Tab 은 창 밖으로 나가지 않는다.
	const HWND Order[] = { m_hFind, m_hReplace, m_hCase, m_hPrevious, m_hNext, m_hReplaceButton, m_hReplaceAll,
		m_hClose };
	constexpr int nCount = 8;
	int nAt = 0;
	while (nAt < nCount && Order[nAt] != _hFrom) { ++nAt; }
	for (int i = _bBackwards ? nAt - 1 : nAt + 1; i >= 0 && i < nCount; i += _bBackwards ? -1 : 1)
	{
		if (!is_shown(Order[i])) { continue; }
		::SetFocus(Order[i]);
		if (Order[i] == m_hFind || Order[i] == m_hReplace) { ::SendMessageW(Order[i], EM_SETSEL, 0, -1); }
		return;
	}
	if (!_bBackwards) { ::SetFocus(m_pEditor->m_hWnd); }
}
