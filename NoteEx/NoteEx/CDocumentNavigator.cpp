#include "CDocumentNavigator.h"
#include "CThreadModalGuard.h"

// windows.h 의 CreateEvent 매크로가 repositories.h 의 멤버 이름을 바꾸기 전에 걷는다
// (CDocumentPage.cpp 와 같은 순서 계약).
#ifdef CreateEvent
#undef CreateEvent
#endif

#include "pynote/core/domain/date_time_formatter.h"
#include "pynote/core/domain/time_zone_resolver.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/platform/win32_time_zone_resolver.h"

#include <D2DWrapp/D2DDevice.h>
#include <D2DWrapp/D2DText.h>

#include <commctrl.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

#pragma comment(lib, "D2DWrapp")
#pragma comment(lib, "Comctl32")

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace shell = pynote::shell;
	namespace storage = pynote::core::storage;

	constexpr wchar_t NAVIGATOR_CLASS[] = L"NoteExDocumentNavigator";
	// 원본 Qt 배치 실측(오프스크린, 96 DPI): 여백 9, 간격 6, 최소 폭 260.
	constexpr int MARGIN_DIP = 9;
	constexpr int GAP_DIP = 6;
	constexpr int TITLE_DIP = 16;
	constexpr int INPUT_DIP = 23;
	constexpr int BUTTON_DIP = 25;
	constexpr int COMBO_WIDTH_DIP = 90;
	constexpr int COMBO_DROP_DIP = 200;
	constexpr int CLEAR_DIP = 21;
	constexpr int MINIMUM_WIDTH_DIP = 260;
	constexpr float ITEM_INSET_DIP = 3.0f;
	constexpr float LAYOUT_UNBOUNDED_DIP = 100000.0f;
	constexpr UINT_PTR CONTROL_SUBCLASS_ID = 1;
	constexpr UINT_PTR TOOLTIP_TOOL_ID = 1;

	std::wstring wide(const std::string& _sValue)
	{
		if (_sValue.empty()) { return(std::wstring{}); }
		const int nSize = static_cast<int>(_sValue.size());
		const int nLength = ::MultiByteToWideChar(CP_UTF8, 0, _sValue.data(), nSize, nullptr, 0);
		std::wstring sResult(static_cast<std::size_t>(nLength), L'\0');
		::MultiByteToWideChar(CP_UTF8, 0, _sValue.data(), nSize, sResult.data(), nLength);
		return(sResult);
	}

	std::string narrow(const std::wstring& _sValue)
	{
		if (_sValue.empty()) { return(std::string{}); }
		const int nSize = static_cast<int>(_sValue.size());
		const int nLength = ::WideCharToMultiByte(CP_UTF8, 0, _sValue.data(), nSize, nullptr, 0, nullptr, nullptr);
		std::string sResult(static_cast<std::size_t>(nLength), '\0');
		::WideCharToMultiByte(CP_UTF8, 0, _sValue.data(), nSize, sResult.data(), nLength, nullptr, nullptr);
		return(sResult);
	}

	std::wstring window_text(HWND _hWnd)
	{
		const int nLength = ::GetWindowTextLengthW(_hWnd);
		if (nLength <= 0) { return(std::wstring{}); }
		std::wstring sText(static_cast<std::size_t>(nLength) + 1, L'\0');
		const int nRead = ::GetWindowTextW(_hWnd, sText.data(), nLength + 1);
		sText.resize(static_cast<std::size_t>((std::max)(0, nRead)));
		return(sText);
	}

	bool is_visible_style(HWND _hWnd)
	{
		return(_hWnd && (::GetWindowLongPtrW(_hWnd, GWL_STYLE) & WS_VISIBLE) != 0);
	}

	// ---- 제품용 모달 대화상자 --------------------------------------------------------------

	// 리소스 파일 없이 만드는 DLGTEMPLATE 다. 항목은 DWORD 경계에 놓인다.
	class C_DIALOG_TEMPLATE
	{
	public:
		C_DIALOG_TEMPLATE(const std::wstring& _sTitle, short _nWidth, short _nHeight, WORD _nItems)
		{
			this->put_dword_(DS_SHELLFONT | DS_MODALFRAME | WS_POPUP | WS_CAPTION | WS_SYSMENU);
			this->put_dword_(0);
			m_Words.push_back(_nItems);
			this->put_rect_(0, 0, _nWidth, _nHeight);
			m_Words.push_back(0); // 메뉴 없음
			m_Words.push_back(0); // 기본 대화상자 클래스
			this->put_string_(_sTitle);
			m_Words.push_back(9); // 글꼴 크기
			this->put_string_(L"MS Shell Dlg");
		}

		void Item(DWORD _nStyle, short _nX, short _nY, short _nWidth, short _nHeight, WORD _nId,
			WORD _nClassAtom, const std::wstring& _sText)
		{
			if (m_Words.size() % 2 != 0) { m_Words.push_back(0); }
			this->put_dword_(_nStyle | WS_CHILD | WS_VISIBLE);
			this->put_dword_(0);
			this->put_rect_(_nX, _nY, _nWidth, _nHeight);
			m_Words.push_back(_nId);
			m_Words.push_back(0xffff);
			m_Words.push_back(_nClassAtom);
			this->put_string_(_sText);
			m_Words.push_back(0); // 생성 데이터 없음
		}

		const DLGTEMPLATE* Get() const { return(reinterpret_cast<const DLGTEMPLATE*>(m_Words.data())); }

	private:
		void put_dword_(DWORD _nValue)
		{
			m_Words.push_back(LOWORD(_nValue));
			m_Words.push_back(HIWORD(_nValue));
		}
		void put_rect_(short _nX, short _nY, short _nWidth, short _nHeight)
		{
			for (const short nValue : { _nX, _nY, _nWidth, _nHeight }) { m_Words.push_back(static_cast<WORD>(nValue)); }
		}
		void put_string_(const std::wstring& _sText)
		{
			for (const wchar_t ch : _sText) { m_Words.push_back(static_cast<WORD>(ch)); }
			m_Words.push_back(0);
		}
		std::vector<WORD> m_Words;
	};

	constexpr WORD ATOM_BUTTON = 0x0080;
	constexpr WORD ATOM_EDIT = 0x0081;
	constexpr WORD ATOM_STATIC = 0x0082;
	constexpr WORD ID_PROMPT_LABEL = 100;
	constexpr WORD ID_PROMPT_EDIT = 101;
	constexpr WORD ID_PROMPT_ICON = 102;

	struct S_INPUT_PROMPT
	{
		std::wstring sLabel;
		std::wstring sInitial;
		std::wstring sResult;
	};

	// 원본 QInputDialog/QMessageBox 는 부모 창 가운데에 뜬다. 작업 영역 밖으로는 내보내지 않는다.
	void center_over_owner(HWND _hDialog)
	{
		const HWND hOwner = ::GetWindow(_hDialog, GW_OWNER);
		MONITORINFO Monitor{ sizeof(Monitor) };
		if (!::GetMonitorInfoW(::MonitorFromWindow(hOwner ? hOwner : _hDialog, MONITOR_DEFAULTTONEAREST),
			&Monitor))
		{
			return;
		}
		RECT Base = Monitor.rcWork;
		if (hOwner && ::IsWindowVisible(hOwner) && !::IsIconic(hOwner)) { ::GetWindowRect(hOwner, &Base); }
		RECT Dialog{};
		::GetWindowRect(_hDialog, &Dialog);
		const LONG nWidth = Dialog.right - Dialog.left;
		const LONG nHeight = Dialog.bottom - Dialog.top;
		LONG nLeft = Base.left + (Base.right - Base.left - nWidth) / 2;
		LONG nTop = Base.top + (Base.bottom - Base.top - nHeight) / 2;
		nLeft = (std::max)(Monitor.rcWork.left, (std::min)(nLeft, Monitor.rcWork.right - nWidth));
		nTop = (std::max)(Monitor.rcWork.top, (std::min)(nTop, Monitor.rcWork.bottom - nHeight));
		::SetWindowPos(_hDialog, nullptr, nLeft, nTop, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
	}

	// MessageBoxW 는 모니터 가운데에 뜨므로 활성화 직전에 옮긴다.
	thread_local HHOOK t_hMessageHook = nullptr;

	LRESULT CALLBACK message_box_hook(int _nCode, WPARAM _wParam, LPARAM _lParam)
	{
		const HHOOK hHook = t_hMessageHook;
		if (_nCode == HCBT_ACTIVATE && hHook)
		{
			const HWND hWindow = reinterpret_cast<HWND>(_wParam);
			wchar_t szClass[16]{};
			::GetClassNameW(hWindow, szClass, 16);
			if (::wcscmp(szClass, L"#32770") == 0)
			{
				center_over_owner(hWindow);
				::UnhookWindowsHookEx(hHook);
				t_hMessageHook = nullptr;
			}
		}
		return(::CallNextHookEx(hHook, _nCode, _wParam, _lParam));
	}

	INT_PTR CALLBACK input_prompt_procedure(HWND _hDialog, UINT _uMessage, WPARAM _wParam, LPARAM _lParam)
	{
		if (_uMessage == WM_INITDIALOG)
		{
			center_over_owner(_hDialog);
			::SetWindowLongPtrW(_hDialog, DWLP_USER, _lParam);
			const auto* pPrompt = reinterpret_cast<const S_INPUT_PROMPT*>(_lParam);
			const HWND hEdit = ::GetDlgItem(_hDialog, ID_PROMPT_EDIT);
			::SetDlgItemTextW(_hDialog, ID_PROMPT_LABEL, pPrompt->sLabel.c_str());
			::SendMessageW(hEdit, EM_SETLIMITTEXT, 32767, 0); // QLineEdit 기본 maxLength
			::SetWindowTextW(hEdit, pPrompt->sInitial.c_str());
			::SendMessageW(hEdit, EM_SETSEL, 0, -1);
			::SetFocus(hEdit);
			return(FALSE);
		}
		if (_uMessage == WM_COMMAND)
		{
			const WORD nId = LOWORD(_wParam);
			if (nId == IDOK)
			{
				auto* pPrompt = reinterpret_cast<S_INPUT_PROMPT*>(::GetWindowLongPtrW(_hDialog, DWLP_USER));
				pPrompt->sResult = window_text(::GetDlgItem(_hDialog, ID_PROMPT_EDIT));
				::EndDialog(_hDialog, IDOK);
				return(TRUE);
			}
			if (nId == IDCANCEL) { ::EndDialog(_hDialog, IDCANCEL); return(TRUE); }
		}
		return(FALSE);
	}

	INT_PTR CALLBACK confirm_prompt_procedure(HWND _hDialog, UINT _uMessage, WPARAM _wParam, LPARAM _lParam)
	{
		if (_uMessage == WM_INITDIALOG)
		{
			center_over_owner(_hDialog);
			::SetDlgItemTextW(_hDialog, ID_PROMPT_LABEL, reinterpret_cast<const wchar_t*>(_lParam));
			::SendDlgItemMessageW(_hDialog, ID_PROMPT_ICON, STM_SETICON,
				reinterpret_cast<WPARAM>(::LoadIconW(nullptr, IDI_WARNING)), 0);
			::SendMessageW(_hDialog, DM_SETDEFID, IDNO, 0);
			::SetFocus(::GetDlgItem(_hDialog, IDNO));
			return(FALSE);
		}
		if (_uMessage == WM_COMMAND)
		{
			const WORD nId = LOWORD(_wParam);
			if (nId == IDYES) { ::EndDialog(_hDialog, IDYES); return(TRUE); }
			// Escape 와 닫기 단추는 원본처럼 No 다.
			if (nId == IDNO || nId == IDCANCEL) { ::EndDialog(_hDialog, IDNO); return(TRUE); }
		}
		return(FALSE);
	}

	HWND root_of(HWND _hWnd)
	{
		return(_hWnd ? ::GetAncestor(_hWnd, GA_ROOT) : nullptr);
	}
}

std::wstring pynote::shell::DecodeErrorText(const std::string& _sText)
{
	if (_sText.empty()) { return(std::wstring{}); }
	const int nSize = static_cast<int>(_sText.size());
	// core 의 일부 오류 문안은 u8 이 아닌 좁은 리터럴이라 CP949 바이트다(NoteExCore 는 /utf-8 이 없다).
	UINT nCodePage = CP_UTF8;
	DWORD nFlags = MB_ERR_INVALID_CHARS;
	int nLength = ::MultiByteToWideChar(nCodePage, nFlags, _sText.data(), nSize, nullptr, 0);
	if (nLength <= 0)
	{
		nCodePage = 949;
		nFlags = 0;
		nLength = ::MultiByteToWideChar(nCodePage, nFlags, _sText.data(), nSize, nullptr, 0);
	}
	if (nLength <= 0) { return(std::wstring{}); }
	std::wstring sResult(static_cast<std::size_t>(nLength), L'\0');
	::MultiByteToWideChar(nCodePage, nFlags, _sText.data(), nSize, sResult.data(), nLength);
	return(sResult);
}

pynote::shell::S_DOCUMENT_PROMPTS pynote::shell::MakeWin32DocumentPrompts(HINSTANCE _hInstance)
{
	S_DOCUMENT_PROMPTS Prompts;
	Prompts.InputText = [_hInstance](HWND _hOwner, const std::wstring& _sTitle, const std::wstring& _sLabel,
		const std::wstring& _sInitial) -> std::optional<std::wstring>
	{
		C_DIALOG_TEMPLATE Template(_sTitle, 220, 62, 4);
		Template.Item(SS_LEFT | SS_NOPREFIX, 7, 7, 206, 10, ID_PROMPT_LABEL, ATOM_STATIC, L"");
		Template.Item(ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP, 7, 20, 206, 13, ID_PROMPT_EDIT, ATOM_EDIT, L"");
		Template.Item(BS_DEFPUSHBUTTON | WS_TABSTOP, 109, 41, 50, 14, IDOK, ATOM_BUTTON, L"OK");
		Template.Item(BS_PUSHBUTTON | WS_TABSTOP, 163, 41, 50, 14, IDCANCEL, ATOM_BUTTON, L"Cancel");
		S_INPUT_PROMPT Prompt{ _sLabel, _sInitial, {} };
		const HWND hOwner = root_of(_hOwner);
		const C_THREAD_MODAL_GUARD Modal(hOwner);
		if (::DialogBoxIndirectParamW(_hInstance, Template.Get(), hOwner, &input_prompt_procedure,
			reinterpret_cast<LPARAM>(&Prompt)) != IDOK)
		{
			return(std::nullopt);
		}
		return(Prompt.sResult);
	};
	Prompts.ConfirmDefaultNo = [_hInstance](HWND _hOwner, const std::wstring& _sTitle,
		const std::wstring& _sText) -> bool
	{
		C_DIALOG_TEMPLATE Template(_sTitle, 260, 70, 4);
		Template.Item(SS_ICON, 7, 10, 20, 20, ID_PROMPT_ICON, ATOM_STATIC, L"");
		Template.Item(SS_LEFT | SS_NOPREFIX, 34, 10, 218, 30, ID_PROMPT_LABEL, ATOM_STATIC, L"");
		Template.Item(BS_PUSHBUTTON | WS_TABSTOP, 148, 49, 50, 14, IDYES, ATOM_BUTTON, L"&Yes");
		Template.Item(BS_DEFPUSHBUTTON | WS_TABSTOP, 203, 49, 50, 14, IDNO, ATOM_BUTTON, L"&No");
		const HWND hOwner = root_of(_hOwner);
		const C_THREAD_MODAL_GUARD Modal(hOwner);
		return(::DialogBoxIndirectParamW(_hInstance, Template.Get(), hOwner, &confirm_prompt_procedure,
			reinterpret_cast<LPARAM>(_sText.c_str())) == IDYES);
	};
	Prompts.Message = [](HWND _hOwner, E_DOCUMENT_MESSAGE _eKind, const std::wstring& _sTitle,
		const std::wstring& _sText)
	{
		const HWND hOwner = root_of(_hOwner);
		const C_THREAD_MODAL_GUARD Modal(hOwner);
		t_hMessageHook = ::SetWindowsHookExW(WH_CBT, &message_box_hook, nullptr, ::GetCurrentThreadId());
		::MessageBoxW(hOwner, _sText.c_str(), _sTitle.c_str(),
			MB_OK | (_eKind == E_DOCUMENT_MESSAGE::Warning ? MB_ICONWARNING : MB_ICONERROR));
		if (t_hMessageHook) { ::UnhookWindowsHookEx(t_hMessageHook); }
		t_hMessageHook = nullptr;
	};
	return(Prompts);
}

struct C_DOCUMENT_NAVIGATOR::S_STATE
{
	shell::S_DOCUMENT_NAVIGATOR_CONTEXT Context;
	shell::S_DOCUMENT_NAVIGATOR_EVENTS Events;
	shell::S_DOCUMENT_NAVIGATOR_HOST Host;
	HINSTANCE hInstance{ nullptr };
	HWND hWnd{ nullptr };
	HWND hTitle{ nullptr };
	HWND hSearch{ nullptr };
	HWND hPlaceholder{ nullptr };
	HWND hClear{ nullptr };
	HWND hView{ nullptr };
	HWND hList{ nullptr };
	HWND hNew{ nullptr };
	HWND hRename{ nullptr };
	HWND hArchive{ nullptr };
	HWND hTrash{ nullptr };
	HWND hRestore{ nullptr };
	HWND hPurge{ nullptr };
	HWND hTooltip{ nullptr };
	HFONT hFont{ nullptr };
	UINT nDpi{ USER_DEFAULT_SCREEN_DPI };
	std::wstring sFontFamily;
	float fFontSizeDip{ 12.0f };
	domain::C_TIME_ZONE_RESOLVER TimeZone{ pynote::platform::MakeWin32SystemTimeZoneResolver() };
	std::vector<app::S_DOCUMENT_SUMMARY> Summaries;
	std::vector<std::wstring> Texts;
	app::E_DOCUMENT_VIEW eView{ app::E_DOCUMENT_VIEW::Active };
	// Qt 의 current 항목이다. 선택 표시 없이도 있을 수 있다(초점을 받으면 첫 행).
	int nCurrent{ -1 };
	// 마지막 마우스 누름이 닿은 문서다(Qt 의 pressedIndex). 두 번 누름은 이 문서만 연다.
	std::string sPressedId;
	// 마우스 누름이 목록에 초점을 주는 동안이다. 이때의 WM_SETFOCUS 는 current 를 만들지 않는다.
	bool bPointerFocus{ false };
	std::uint64_t nGeneration{ 0 };
	bool bViewCancelled{ false };
	int nTooltipRow{ -1 };
	std::wstring sTooltipText;
	Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> pTarget;
	Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> pBrush;

	int Scale(int _nDip) const { return(::MulDiv(_nDip, static_cast<int>(nDpi), USER_DEFAULT_SCREEN_DPI)); }

	void Log(const std::wstring& _sText) const
	{
		if (Context.Log) { Context.Log(_sText); }
	}

	std::wstring LastError() const { return(shell::DecodeErrorText(Context.pDatabase->LastError())); }

	// ---- 생성 ------------------------------------------------------------------------------

	HWND create_child(const wchar_t* _pszClass, const wchar_t* _pszText, DWORD _nStyle, DWORD _nExStyle,
		HWND _hParent, UINT _nId) const
	{
		return(::CreateWindowExW(_nExStyle, _pszClass, _pszText, WS_CHILD | _nStyle, 0, 0, 10, 10,
			_hParent, reinterpret_cast<HMENU>(static_cast<UINT_PTR>(_nId)), hInstance, nullptr));
	}

	bool create_children()
	{
		constexpr DWORD PUSH = WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON;
		hTitle = create_child(L"STATIC", L"문서", WS_VISIBLE | SS_LEFT | SS_NOPREFIX, 0, hWnd, 0);
		hSearch = create_child(L"EDIT", L"", WS_VISIBLE | WS_TABSTOP | WS_CLIPCHILDREN | ES_AUTOHSCROLL,
			WS_EX_CLIENTEDGE, hWnd, shell::IDC_NAVIGATOR_SEARCH);
		hClear = create_child(L"BUTTON", L"×", BS_PUSHBUTTON, 0, hWnd, shell::IDC_NAVIGATOR_CLEAR);
		hView = create_child(L"COMBOBOX", L"", WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, 0,
			hWnd, shell::IDC_NAVIGATOR_VIEW);
		hList = create_child(L"LISTBOX", L"", WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | WS_HSCROLL | LBS_NOTIFY |
			LBS_OWNERDRAWFIXED | LBS_HASSTRINGS | LBS_NOINTEGRALHEIGHT, WS_EX_CLIENTEDGE, hWnd,
			shell::IDC_NAVIGATOR_LIST);
		hNew = create_child(L"BUTTON", L"새 문서", PUSH, 0, hWnd, shell::IDC_NAVIGATOR_NEW);
		hRename = create_child(L"BUTTON", L"이름 변경", PUSH, 0, hWnd, shell::IDC_NAVIGATOR_RENAME);
		hArchive = create_child(L"BUTTON", L"보관", PUSH, 0, hWnd, shell::IDC_NAVIGATOR_ARCHIVE);
		hTrash = create_child(L"BUTTON", L"휴지통", PUSH, 0, hWnd, shell::IDC_NAVIGATOR_TRASH);
		hRestore = create_child(L"BUTTON", L"복구", PUSH, 0, hWnd, shell::IDC_NAVIGATOR_RESTORE);
		hPurge = create_child(L"BUTTON", L"완전 삭제…", PUSH, 0, hWnd, shell::IDC_NAVIGATOR_PURGE);
		if (!hTitle || !hSearch || !hClear || !hView || !hList || !hNew || !hRename || !hArchive || !hTrash ||
			!hRestore || !hPurge) { return(false); }
		// 클래식 EDIT 는 EM_SETCUEBANNER 가 comctl32 v6 전용이라 자리표시 STATIC 을 겹친다
		// (SS_NOTIFY 가 없어 마우스는 EDIT 로 통과한다).
		hPlaceholder = create_child(L"STATIC", L"문서 제목 검색", WS_VISIBLE | SS_LEFT | SS_NOPREFIX |
			SS_CENTERIMAGE, 0, hSearch, 0);
		if (!hPlaceholder) { return(false); }
		for (const wchar_t* pItem : { L"최근 문서", L"보관함", L"휴지통" })
		{
			::SendMessageW(hView, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(pItem));
		}
		::SendMessageW(hView, CB_SETCURSEL, 0, 0);
		::SendMessageW(hSearch, EM_SETLIMITTEXT, 32767, 0);
		// 지움 단추는 초점 순환과 기본 단추에 끼지 않으므로 서브클래스하지 않는다.
		for (const HWND hControl : { hSearch, hView, hList, hNew, hRename, hArchive, hTrash, hRestore, hPurge })
		{
			if (!::SetWindowSubclass(hControl, &S_STATE::control_procedure, CONTROL_SUBCLASS_ID,
				reinterpret_cast<DWORD_PTR>(this))) { return(false); }
		}
		hTooltip = ::CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP |
			TTS_NOPREFIX, 0, 0, 0, 0, hWnd, nullptr, hInstance, nullptr);
		if (!hTooltip) { return(false); }
		TTTOOLINFOW Tool = this->tool_info();
		Tool.uFlags = TTF_SUBCLASS;
		Tool.lpszText = const_cast<wchar_t*>(L"");
		if (!::SendMessageW(hTooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&Tool))) { return(false); }
		return(true);
	}

	TTTOOLINFOW tool_info() const
	{
		TTTOOLINFOW Tool{};
		// comctl32 v6 매니페스트가 없으므로 V1 크기다.
		Tool.cbSize = TTTOOLINFOW_V1_SIZE;
		Tool.hwnd = hList;
		Tool.uId = TOOLTIP_TOOL_ID;
		return(Tool);
	}

	void apply_dpi()
	{
		nDpi = ::GetDpiForWindow(hWnd);
		if (nDpi == 0) { nDpi = USER_DEFAULT_SCREEN_DPI; }
		NONCLIENTMETRICSW Metrics{};
		Metrics.cbSize = sizeof(Metrics);
		sFontFamily = L"Segoe UI";
		fFontSizeDip = 12.0f;
		if (::SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(Metrics), &Metrics, 0,
			USER_DEFAULT_SCREEN_DPI) != FALSE)
		{
			sFontFamily = Metrics.lfMessageFont.lfFaceName;
			const LONG nHeight = Metrics.lfMessageFont.lfHeight;
			if (nHeight != 0) { fFontSizeDip = static_cast<float>(nHeight < 0 ? -nHeight : nHeight); }
		}
		LOGFONTW Font = Metrics.lfMessageFont;
		Font.lfHeight = -Scale(static_cast<int>(fFontSizeDip));
		::wcsncpy_s(Font.lfFaceName, sFontFamily.c_str(), _TRUNCATE);
		const HFONT hPrevious = hFont;
		hFont = ::CreateFontIndirectW(&Font);
		for (const HWND hControl : { hTitle, hSearch, hPlaceholder, hClear, hView, hList, hNew, hRename, hArchive,
			hTrash, hRestore, hPurge })
		{
			::SendMessageW(hControl, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
		}
		if (hPrevious) { ::DeleteObject(hPrevious); }
		pBrush.Reset();
		pTarget.Reset();
		::SendMessageW(hList, LB_SETITEMHEIGHT, 0, this->item_height_px());
		::SendMessageW(hTooltip, TTM_SETMAXTIPWIDTH, 0, Scale(400));
	}

	IDWriteTextFormat* text_format() const
	{
		return(Context.pText ? Context.pText->GetFormat(sFontFamily.c_str(), fFontSizeDip) : nullptr);
	}

	D2D1_SIZE_F measure(const std::wstring& _sText) const
	{
		IDWriteTextFormat* pFormat = this->text_format();
		if (!pFormat) { return(D2D1::SizeF(0.0f, fFontSizeDip * 4.0f * 1.34f)); }
		return(Context.pText->CreateLayout(_sText.c_str(), pFormat, LAYOUT_UNBOUNDED_DIP).Measure());
	}

	// 원본 항목은 네 줄이다. CEILING: 행 높이는 네 줄 고정이다 - 제목에 개행이 든 문서가
	// 생기면 가변 높이(LBS_OWNERDRAWVARIABLE)로 바꾼다.
	int item_height_px() const
	{
		const float fHeight = this->measure(L"0\n0\n0\n0").height + 2.0f;
		const int nHeight = static_cast<int>(std::ceil(fHeight * static_cast<float>(nDpi) / 96.0f));
		return((std::min)(255, (std::max)(1, nHeight)));
	}

	// ---- 배치 ------------------------------------------------------------------------------

	void layout()
	{
		if (!hWnd || !hList) { return; }
		RECT Client{};
		::GetClientRect(hWnd, &Client);
		const int nMargin = Scale(MARGIN_DIP);
		const int nGap = Scale(GAP_DIP);
		const int nInput = Scale(INPUT_DIP);
		const int nButton = Scale(BUTTON_DIP);
		const int nWidth = (std::max)(1, static_cast<int>(Client.right) - 2 * nMargin);
		int nY = nMargin;
		::MoveWindow(hTitle, nMargin, nY, nWidth, Scale(TITLE_DIP), TRUE);
		nY += Scale(TITLE_DIP) + nGap;
		const int nCombo = (std::min)(Scale(COMBO_WIDTH_DIP), nWidth);
		const int nField = (std::max)(1, nWidth - nGap - nCombo);
		const bool bClear = ::GetWindowTextLengthW(hSearch) > 0;
		const int nClear = bClear ? (std::min)(Scale(CLEAR_DIP), nField) : 0;
		::MoveWindow(hSearch, nMargin, nY, (std::max)(1, nField - nClear), nInput, TRUE);
		::MoveWindow(hClear, nMargin + nField - nClear, nY, nClear, nInput, TRUE);
		::ShowWindow(hClear, bClear ? SW_SHOWNA : SW_HIDE);
		// 콤보 창 높이는 펼친 목록 높이다.
		::MoveWindow(hView, nMargin + nField + nGap, nY, nCombo, Scale(COMBO_DROP_DIP), TRUE);
		RECT Text{};
		::SendMessageW(hSearch, EM_GETRECT, 0, reinterpret_cast<LPARAM>(&Text));
		::MoveWindow(hPlaceholder, Text.left + Scale(2), Text.top, (std::max)(1L, Text.right - Text.left - Scale(2)),
			(std::max)(1L, Text.bottom - Text.top), TRUE);
		nY += nInput + nGap;
		const int nStateTop = static_cast<int>(Client.bottom) - nMargin - nButton;
		const int nCommandTop = nStateTop - nGap - nButton;
		::MoveWindow(hList, nMargin, nY, nWidth, (std::max)(1, nCommandTop - nGap - nY), TRUE);
		this->layout_row({ hNew, hRename }, nMargin, nCommandTop, nWidth, nButton);
		this->layout_row({ hArchive, hTrash, hRestore, hPurge }, nMargin, nStateTop, nWidth, nButton);
	}

	// 숨은 단추는 자리를 차지하지 않고 보이는 단추가 폭을 나눠 갖는다(QHBoxLayout).
	void layout_row(std::initializer_list<HWND> _Buttons, int _nX, int _nY, int _nWidth, int _nHeight) const
	{
		std::vector<HWND> Visible;
		for (const HWND hButton : _Buttons)
		{
			if (is_visible_style(hButton)) { Visible.push_back(hButton); }
		}
		if (Visible.empty()) { return; }
		const int nCount = static_cast<int>(Visible.size());
		const int nGap = Scale(GAP_DIP);
		const int nEach = (std::max)(1, (_nWidth - nGap * (nCount - 1)) / nCount);
		for (int nIndex = 0; nIndex < nCount; ++nIndex)
		{
			const int nLeft = _nX + nIndex * (nEach + nGap);
			const int nWidth = nIndex == nCount - 1 ? (std::max)(1, _nX + _nWidth - nLeft) : nEach;
			::MoveWindow(Visible[static_cast<std::size_t>(nIndex)], nLeft, _nY, nWidth, _nHeight, TRUE);
		}
	}

	void update_command_visibility()
	{
		const bool bActive = eView == app::E_DOCUMENT_VIEW::Active;
		const bool bTrashed = eView == app::E_DOCUMENT_VIEW::Trashed;
		::SetWindowTextW(hRestore, bTrashed ? L"복구" : L"보관 해제");
		::ShowWindow(hRestore, !bActive ? SW_SHOWNA : SW_HIDE);
		::ShowWindow(hRename, !bTrashed ? SW_SHOWNA : SW_HIDE);
		::ShowWindow(hArchive, bActive ? SW_SHOWNA : SW_HIDE);
		::ShowWindow(hTrash, !bTrashed ? SW_SHOWNA : SW_HIDE);
		::ShowWindow(hPurge, bTrashed ? SW_SHOWNA : SW_HIDE);
		this->layout();
	}

	// ---- 목록 ------------------------------------------------------------------------------

	std::wstring format_time(std::int64_t _nEpochUs) const
	{
		const std::string sZone = narrow(Context.sTimeZone);
		domain::S_TIME_ZONE_RESOLUTION Resolution = TimeZone.Resolve(sZone, _nEpochUs);
		// 원본 _format_time 은 유효하지 않은 시간대를 로컬로 되돌린다.
		if (!Resolution.bValid) { Resolution = TimeZone.Resolve("system", _nEpochUs); }

		if (!Resolution.bValid) { return(std::wstring{}); }
		domain::S_DATE_TIME_VIEW View;
		View.nYear = static_cast<int>(Resolution.nYear);
		View.nMonth = Resolution.nMonth;
		View.nDay = Resolution.nDay;
		View.nHour = Resolution.nHour;
		View.nMinute = Resolution.nMinute;
		View.nSecond = Resolution.nSecond;
		View.nMillisecond = Resolution.nMillisecond;
		View.nUtcOffsetSeconds = Resolution.nUtcOffsetSeconds;
		View.sTimeZoneAbbreviation = Resolution.sAbbreviation;
		View.bValid = true;
		return(wide(domain::FormatDateTime(View, narrow(Context.sTimeFormat))));
	}

	std::wstring summary_text(const app::S_DOCUMENT_SUMMARY& _Summary) const
	{
		return(wide(_Summary.Document.sTitle) + L"\n생성 " + this->format_time(_Summary.Document.nCreatedAtUs) +
			L"\n수정 " + this->format_time(_Summary.Document.nUpdatedAtUs) + L"\n" +
			std::to_wstring(_Summary.nCardCount) + L"개 카드 · " + std::to_wstring(_Summary.nCharacterCount) + L"자");
	}

	// 문서 명령 대상의 단일 출처다. 강조된 행이 있으면 그것이 대상이고, 강조가 없을 때만
	// 선택 표시 없는 current 를 쓴다. LISTBOX 는 누름에서 강조를 옮기고 통지는 뗄 때 보낸다.
	std::optional<std::string> current_id() const
	{
		const LRESULT nSelected = ::SendMessageW(hList, LB_GETCURSEL, 0, 0);
		const int nRow = nSelected >= 0 ? static_cast<int>(nSelected) : nCurrent;
		if (nRow < 0 || nRow >= static_cast<int>(Summaries.size())) { return(std::nullopt); }
		return(Summaries[static_cast<std::size_t>(nRow)].Document.sId);
	}

	bool select(const std::string& _sDocumentId)
	{
		for (std::size_t nRow = 0; nRow < Summaries.size(); ++nRow)
		{
			if (Summaries[nRow].Document.sId != _sDocumentId) { continue; }
			nCurrent = static_cast<int>(nRow);
			::SendMessageW(hList, LB_SETCURSEL, nRow, 0);
			return(true);
		}
		return(false);
	}

	bool refresh()
	{
		const std::optional<std::string> sSelected = this->current_id();
		std::vector<app::S_DOCUMENT_SUMMARY> Loaded;
		if (Context.pService->ListSummaries(eView, narrow(window_text(hSearch)), &Loaded) !=
			app::E_DOCUMENT_RESULT::Ok)
		{
			this->Log(L"문서 목록을 읽지 못했습니다: " + this->LastError());
			return(false);
		}
		Summaries = std::move(Loaded);
		Texts.clear();
		int nExtent = 0;
		for (const app::S_DOCUMENT_SUMMARY& Summary : Summaries)
		{
			Texts.push_back(this->summary_text(Summary));
			const float fWidth = this->measure(Texts.back()).width + 2.0f * ITEM_INSET_DIP;
			nExtent = (std::max)(nExtent, static_cast<int>(std::ceil(fWidth * static_cast<float>(nDpi) / 96.0f)));
		}
		++nGeneration;
		nCurrent = -1;
		::SendMessageW(hList, WM_SETREDRAW, FALSE, 0);
		::SendMessageW(hList, LB_RESETCONTENT, 0, 0);
		for (const std::wstring& sText : Texts)
		{
			::SendMessageW(hList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(sText.c_str()));
		}
		::SendMessageW(hList, LB_SETHORIZONTALEXTENT, static_cast<WPARAM>(nExtent), 0);
		::SendMessageW(hList, WM_SETREDRAW, TRUE, 0);
		if (sSelected) { this->select(*sSelected); }
		// 행 내용이 바뀌었으므로 다음 마우스 이동이 툴팁을 다시 잡게 한다.
		nTooltipRow = -2;
		this->set_tooltip_row(-1);
		::InvalidateRect(hList, nullptr, TRUE);
		return(true);
	}

	void apply_view(app::E_DOCUMENT_VIEW _eView)
	{
		eView = _eView;
		this->refresh();
		this->update_command_visibility();
	}

	void apply_combo_selection()
	{
		const LRESULT nIndex = ::SendMessageW(hView, CB_GETCURSEL, 0, 0);
		if (nIndex < 0) { return; }
		const auto eSelected = static_cast<app::E_DOCUMENT_VIEW>(nIndex);
		if (eSelected != eView) { this->apply_view(eSelected); }
	}

	// ---- 툴팁과 히트 테스트 ----------------------------------------------------------------

	int row_at(LPARAM _lPoint) const
	{
		const LRESULT nHit = ::SendMessageW(hList, LB_ITEMFROMPOINT, 0, _lPoint);
		const int nRow = static_cast<int>(LOWORD(nHit));
		if (HIWORD(nHit) != 0 || nRow >= static_cast<int>(Summaries.size())) { return(-1); }
		RECT Item{};
		if (::SendMessageW(hList, LB_GETITEMRECT, static_cast<WPARAM>(nRow), reinterpret_cast<LPARAM>(&Item)) == LB_ERR)
		{
			return(-1);
		}
		const POINT Point{ static_cast<short>(LOWORD(_lPoint)), static_cast<short>(HIWORD(_lPoint)) };
		return(::PtInRect(&Item, Point) ? nRow : -1);
	}

	// 원본 item.setToolTip(title).
	void set_tooltip_row(int _nRow)
	{
		if (!hTooltip) { return; }
		if (_nRow == nTooltipRow) { return; }
		nTooltipRow = _nRow;
		TTTOOLINFOW Tool = this->tool_info();
		sTooltipText.clear();
		if (_nRow >= 0)
		{
			sTooltipText = wide(Summaries[static_cast<std::size_t>(_nRow)].Document.sTitle);
			::SendMessageW(hList, LB_GETITEMRECT, static_cast<WPARAM>(_nRow), reinterpret_cast<LPARAM>(&Tool.rect));
		}
		::SendMessageW(hTooltip, TTM_POP, 0, 0);
		::SendMessageW(hTooltip, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&Tool));
		Tool.lpszText = sTooltipText.data();
		::SendMessageW(hTooltip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&Tool));
	}

	// ---- 그리기 ----------------------------------------------------------------------------

	bool ensure_target()
	{
		if (pTarget) { return(true); }
		if (!Context.pDevice || !Context.pDevice->GetFactory()) { return(false); }
		const D2D1_RENDER_TARGET_PROPERTIES Properties = D2D1::RenderTargetProperties(
			D2D1_RENDER_TARGET_TYPE_DEFAULT,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
		if (FAILED(Context.pDevice->GetFactory()->CreateDCRenderTarget(&Properties, pTarget.ReleaseAndGetAddressOf())))
		{
			return(false);
		}
		pTarget->SetDpi(static_cast<float>(nDpi), static_cast<float>(nDpi));
		return(SUCCEEDED(pTarget->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f), pBrush.ReleaseAndGetAddressOf())));
	}

	void draw_item(const DRAWITEMSTRUCT& _Draw)
	{
		const bool bRow = _Draw.itemID < Texts.size();
		const bool bSelected = bRow && (_Draw.itemState & ODS_SELECTED) != 0;
		const COLORREF nWindow = ::GetSysColor(COLOR_WINDOW);
		const COLORREF nText = ::GetSysColor(COLOR_WINDOWTEXT);
		COLORREF nBack = nWindow;
		if (bSelected) { nBack = ::GetSysColor(COLOR_HIGHLIGHT); }
		else if (bRow && (_Draw.itemID % 2) != 0)
		{
			// CEILING: 원본 AlternateBase 는 Qt 스타일 팔레트다 - 창 색에 글자 색 4% 를 섞은 근사값이다.
			const auto blend = [](int _nBase, int _nInk) { return((_nBase * 96 + _nInk * 4) / 100); };
			nBack = RGB(blend(GetRValue(nWindow), GetRValue(nText)), blend(GetGValue(nWindow), GetGValue(nText)),
				blend(GetBValue(nWindow), GetBValue(nText)));
		}
		::SetDCBrushColor(_Draw.hDC, nBack);
		::FillRect(_Draw.hDC, &_Draw.rcItem, static_cast<HBRUSH>(::GetStockObject(DC_BRUSH)));
		if (bRow && this->text_format() && this->ensure_target())
		{
			RECT Client{};
			::GetClientRect(hList, &Client);
			// 배경은 GDI 로 칠했으므로 D2D 는 그 위에 글자만 얹는다.
			if (SUCCEEDED(pTarget->BindDC(_Draw.hDC, &Client)))
			{
				const float fScale = 96.0f / static_cast<float>(nDpi);
				const D2D1_RECT_F Clip = D2D1::RectF(_Draw.rcItem.left * fScale, _Draw.rcItem.top * fScale,
					_Draw.rcItem.right * fScale, _Draw.rcItem.bottom * fScale);
				const COLORREF nInk = bSelected ? ::GetSysColor(COLOR_HIGHLIGHTTEXT) : nText;
				const auto Layout = Context.pText->CreateLayout(Texts[_Draw.itemID].c_str(), this->text_format(),
					LAYOUT_UNBOUNDED_DIP);
				pTarget->BeginDraw();
				pTarget->PushAxisAlignedClip(Clip, D2D1_ANTIALIAS_MODE_ALIASED);
				pBrush->SetColor(D2D1::ColorF(GetRValue(nInk) / 255.0f, GetGValue(nInk) / 255.0f,
					GetBValue(nInk) / 255.0f));
				Layout.Draw(pTarget.Get(), pBrush.Get(), D2D1::Point2F(Clip.left + ITEM_INSET_DIP, Clip.top + 1.0f));
				pTarget->PopAxisAlignedClip();
				if (pTarget->EndDraw() == D2DERR_RECREATE_TARGET)
				{
					pBrush.Reset();
					pTarget.Reset();
					::InvalidateRect(hList, nullptr, TRUE);
				}
			}
		}
		if ((_Draw.itemState & ODS_FOCUS) != 0 && (_Draw.itemState & ODS_NOFOCUSRECT) == 0)
		{
			::DrawFocusRect(_Draw.hDC, &_Draw.rcItem);
		}
	}

	// ---- 명령 ------------------------------------------------------------------------------

	shell::S_DOCUMENT_OUTCOME outcome_from(app::E_DOCUMENT_RESULT _eResult) const
	{
		shell::S_DOCUMENT_OUTCOME Outcome;
		Outcome.eSeverity = _eResult == app::E_DOCUMENT_RESULT::Failed ?
			shell::E_DOCUMENT_MESSAGE::Critical : shell::E_DOCUMENT_MESSAGE::Warning;
		Outcome.sMessage = this->LastError();
		// 파이썬 str(KeyError) 는 문안을 작은따옴표로 감싼다.
		if (_eResult == app::E_DOCUMENT_RESULT::NotFound) { Outcome.sMessage = L"'" + Outcome.sMessage + L"'"; }
		return(Outcome);
	}

	shell::S_DOCUMENT_OUTCOME refresh_failure() const
	{
		shell::S_DOCUMENT_OUTCOME Outcome;
		Outcome.sMessage = this->LastError();
		return(Outcome);
	}

	shell::S_DOCUMENT_OUTCOME create(const std::optional<std::wstring>& _sTitle)
	{
		std::optional<std::string> sTitle;
		if (_sTitle) { sTitle = narrow(*_sTitle); }
		domain::S_DOCUMENT Document;
		const auto eResult = Context.pService->CreateDocument(sTitle, &Document);
		if (eResult != app::E_DOCUMENT_RESULT::Ok)
		{
			if (eResult == app::E_DOCUMENT_RESULT::Failed)
			{
				this->Log(L"문서 생성 저장에 실패했습니다: " + this->LastError());
			}
			return(this->outcome_from(eResult));
		}
		this->set_view(app::E_DOCUMENT_VIEW::Active);
		if (!this->refresh()) { return(this->refresh_failure()); }
		this->select(Document.sId);
		if (Events.DocumentsChanged) { Events.DocumentsChanged(); }
		if (Events.StateChanged) { Events.StateChanged(Document.sId); }
		if (Events.Created) { Events.Created(Document.sId); }
		shell::S_DOCUMENT_OUTCOME Outcome;
		Outcome.bOk = true;
		Outcome.Document = std::move(Document);
		return(Outcome);
	}

	using Transition = app::E_DOCUMENT_RESULT(const std::string&, domain::S_DOCUMENT*);

	// 원본 _require_destructive_preflight -> 상태 변경 -> _store_document.
	shell::S_DOCUMENT_OUTCOME store(const std::string& _sDocumentId, const wchar_t* _pszAction, bool _bPreflight,
		const std::function<Transition>& _Apply)
	{
		const std::string sDocumentId = _sDocumentId; // 통지 콜백이 원본 문자열을 갈아도 유지한다.
		if (_bPreflight && Context.DestructivePreflight && !Context.DestructivePreflight(sDocumentId))
		{
			shell::S_DOCUMENT_OUTCOME Outcome;
			Outcome.sMessage = L"편집을 계속하도록 선택해 문서 작업을 취소했습니다.";
			return(Outcome);
		}
		domain::S_DOCUMENT Document;
		const auto eResult = _Apply(sDocumentId, &Document);
		if (eResult != app::E_DOCUMENT_RESULT::Ok)
		{
			if (eResult == app::E_DOCUMENT_RESULT::Failed)
			{
				this->Log(std::wstring(_pszAction) + L" 저장에 실패했습니다: " + this->LastError());
			}
			return(this->outcome_from(eResult));
		}
		if (!this->refresh()) { return(this->refresh_failure()); }
		this->select(sDocumentId);
		if (Events.DocumentsChanged) { Events.DocumentsChanged(); }
		if (Events.StateChanged) { Events.StateChanged(sDocumentId); }
		shell::S_DOCUMENT_OUTCOME Outcome;
		Outcome.bOk = true;
		Outcome.Document = std::move(Document);
		return(Outcome);
	}

	shell::S_DOCUMENT_OUTCOME rename(const std::string& _sDocumentId, const std::wstring& _sTitle)
	{
		return(this->store(_sDocumentId, L"문서 이름 변경", false,
			[this, &_sTitle](const std::string& _sId, domain::S_DOCUMENT* _pOut)
			{ return(Context.pService->RenameDocument(_sId, narrow(_sTitle), _pOut)); }));
	}

	shell::S_DOCUMENT_OUTCOME archive(const std::string& _sDocumentId)
	{
		return(this->store(_sDocumentId, L"문서 보관", true,
			[this](const std::string& _sId, domain::S_DOCUMENT* _pOut)
			{ return(Context.pService->ArchiveDocument(_sId, _pOut)); }));
	}

	shell::S_DOCUMENT_OUTCOME trash(const std::string& _sDocumentId)
	{
		return(this->store(_sDocumentId, L"문서 휴지통 이동", true,
			[this](const std::string& _sId, domain::S_DOCUMENT* _pOut)
			{ return(Context.pService->TrashDocument(_sId, _pOut)); }));
	}

	shell::S_DOCUMENT_OUTCOME restore(const std::string& _sDocumentId)
	{
		return(this->store(_sDocumentId, L"문서 복구", false,
			[this](const std::string& _sId, domain::S_DOCUMENT* _pOut)
			{ return(Context.pService->RestoreDocument(_sId, _pOut)); }));
	}

	shell::S_DOCUMENT_OUTCOME unarchive(const std::string& _sDocumentId)
	{
		return(this->store(_sDocumentId, L"문서 보관 해제", false,
			[this](const std::string& _sId, domain::S_DOCUMENT* _pOut)
			{ return(Context.pService->UnarchiveDocument(_sId, _pOut)); }));
	}

	// 원본 _show_write_error.
	void report(const shell::S_DOCUMENT_OUTCOME& _Outcome) const
	{
		if (_Outcome.bOk || !Context.Prompts.Message) { return; }
		Context.Prompts.Message(root_of(hWnd), _Outcome.eSeverity,
			_Outcome.eSeverity == shell::E_DOCUMENT_MESSAGE::Warning ? L"문서 작업 실패" : L"문서 저장 실패",
			_Outcome.sMessage);
	}

	std::optional<std::wstring> ask_title(const wchar_t* _pszTitle, const std::wstring& _sInitial) const
	{
		if (!Context.Prompts.InputText) { return(std::nullopt); }
		return(Context.Prompts.InputText(root_of(hWnd), _pszTitle, L"문서 제목", _sInitial));
	}

	void set_view(app::E_DOCUMENT_VIEW _eView)
	{
		if (_eView == eView) { return; }
		::SendMessageW(hView, CB_SETCURSEL, static_cast<WPARAM>(_eView), 0);
		this->apply_view(_eView);
	}

	bool invoke(HWND _hButton)
	{
		if (!_hButton) { return(false); }
		if (_hButton == hNew)
		{
			if (const auto sTitle = this->ask_title(L"새 문서", std::wstring{})) { this->report(this->create(*sTitle)); }
			return(true);
		}
		if (_hButton != hRename && _hButton != hArchive && _hButton != hTrash && _hButton != hRestore &&
			_hButton != hPurge) { return(false); }
		// 모달 대화상자 동안 목록이 다시 채워질 수 있으므로 대상 식별자를 먼저 잡는다.
		const std::optional<std::string> sDocumentId = this->current_id();
		if (!sDocumentId) { return(true); }
		if (_hButton == hRename)
		{
			domain::S_DOCUMENT Document;
			if (Context.pRepositories->GetDocument(*sDocumentId, &Document) != storage::E_REPO_RESULT::Ok)
			{
				this->Log(L"이름을 바꿀 문서를 읽지 못했습니다: " + wide(*sDocumentId));
				return(true);
			}
			if (const auto sTitle = this->ask_title(L"문서 이름 변경", wide(Document.sTitle)))
			{
				this->report(this->rename(*sDocumentId, *sTitle));
			}
		}
		else if (_hButton == hArchive) { this->report(this->archive(*sDocumentId)); }
		else if (_hButton == hTrash) { this->report(this->trash(*sDocumentId)); }
		else if (_hButton == hRestore)
		{
			this->report(eView == app::E_DOCUMENT_VIEW::Archived ?
				this->unarchive(*sDocumentId) : this->restore(*sDocumentId));
		}
		else if (eView == app::E_DOCUMENT_VIEW::Trashed && Events.PurgeRequested)
		{
			Events.PurgeRequested(*sDocumentId);
		}
		return(true);
	}

	bool activate_current()
	{
		const std::optional<std::string> sDocumentId = this->current_id();
		if (!sDocumentId) { return(false); }
		if (Events.OpenRequested) { Events.OpenRequested(*sDocumentId); }
		return(true);
	}

	// ---- 메시지 ----------------------------------------------------------------------------

	// 원본 QListWidget 은 마우스 누름에 스크롤하지 않는다. LISTBOX 는 일부만 보이는 행을
	// 끌어올려 포인터 아래 행이 바뀌므로 맨 위 행을 되돌린다.
	LRESULT press_without_scroll(WPARAM _wParam, LPARAM _lParam)
	{
		const LRESULT nTop = ::SendMessageW(hList, LB_GETTOPINDEX, 0, 0);
		::SendMessageW(hList, WM_SETREDRAW, FALSE, 0);
		const LRESULT nResult = ::DefSubclassProc(hList, WM_LBUTTONDOWN, _wParam, _lParam);
		::SendMessageW(hList, LB_SETTOPINDEX, static_cast<WPARAM>(nTop), 0);
		::SendMessageW(hList, WM_SETREDRAW, TRUE, 0);
		::InvalidateRect(hList, nullptr, TRUE);
		return(nResult);
	}

	bool is_pressed_row(int _nRow) const
	{
		return(_nRow >= 0 && Summaries[static_cast<std::size_t>(_nRow)].Document.sId == sPressedId);
	}

	LRESULT press_left(WPARAM _wParam, LPARAM _lParam)
	{
		const int nRow = this->row_at(_lParam);
		sPressedId = nRow >= 0 ? Summaries[static_cast<std::size_t>(nRow)].Document.sId : std::string{};
		// 보낸 메시지나 창을 다시 활성화한 누름은 키 상태로 마우스를 알 수 없어 따로 표시한다.
		bPointerFocus = true;
		const LRESULT nResult = this->press_without_scroll(_wParam, _lParam);
		bPointerFocus = false;
		return(nResult);
	}

	// Qt 목록은 오른쪽·가운데 누름도 항목을 선택한다. 컨텍스트 메뉴는 원본에 없다.
	void press_other(LPARAM _lParam)
	{
		// 선택이 목록을 밀 수 있으므로 누른 행을 먼저 정하고 맨 위 행을 되돌린다.
		const int nRow = this->row_at(_lParam);
		sPressedId = nRow >= 0 ? Summaries[static_cast<std::size_t>(nRow)].Document.sId : std::string{};
		const LRESULT nTop = ::SendMessageW(hList, LB_GETTOPINDEX, 0, 0);
		bPointerFocus = true;
		::SetFocus(hList);
		bPointerFocus = false;
		if (nRow >= 0)
		{
			nCurrent = nRow;
			::SendMessageW(hList, LB_SETCURSEL, static_cast<WPARAM>(nRow), 0);
		}
		::SendMessageW(hList, LB_SETTOPINDEX, static_cast<WPARAM>(nTop), 0);
	}

	static bool is_move_key(WPARAM _nKey)
	{
		return(_nKey == VK_UP || _nKey == VK_DOWN || _nKey == VK_HOME || _nKey == VK_END || _nKey == VK_PRIOR ||
			_nKey == VK_NEXT);
	}

	LRESULT on_list_message(UINT _uMessage, WPARAM _wParam, LPARAM _lParam)
	{
		switch (_uMessage)
		{
		case WM_SETFOCUS:
		{
			const LRESULT nResult = ::DefSubclassProc(hList, _uMessage, _wParam, _lParam);
			// Qt 는 마우스가 아닌 경로로 초점을 받으면 current 가 없을 때 첫 행을 선택 표시 없이 잡는다.
			if (!bPointerFocus && nCurrent < 0 && !Summaries.empty() && ::GetKeyState(VK_LBUTTON) >= 0)
			{
				nCurrent = 0;
				// 캐럿을 옮기면 LISTBOX 가 그 행까지 민다. 원본은 스크롤 위치를 지킨다.
				const LRESULT nTop = ::SendMessageW(hList, LB_GETTOPINDEX, 0, 0);
				::SendMessageW(hList, LB_SETCARETINDEX, 0, FALSE);
				::SendMessageW(hList, LB_SETTOPINDEX, static_cast<WPARAM>(nTop), 0);
			}
			if (Host.Focus) { Host.Focus(hList); }
			return(nResult);
		}
		case WM_RBUTTONDOWN:
		case WM_MBUTTONDOWN:
			this->press_other(_lParam);
			return(0);
		case WM_RBUTTONDBLCLK:
		case WM_MBUTTONDBLCLK:
		{
			if (!this->is_pressed_row(this->row_at(_lParam))) { this->press_other(_lParam); return(0); }
			// 원본 itemActivated 는 왼쪽 단추만 낸다. 다른 단추는 itemDoubleClicked 한 번이다.
			const std::string sDocumentId = sPressedId;
			if (Events.OpenRequested) { Events.OpenRequested(sDocumentId); }
			return(0);
		}
		case WM_LBUTTONDOWN:
			return(this->press_left(_wParam, _lParam));
		case WM_LBUTTONDBLCLK:
		{
			// QAbstractItemView 는 누른 항목이 아닌 곳의 두 번 누름을 새 누름으로 다룬다.
			if (!this->is_pressed_row(this->row_at(_lParam))) { return(this->press_left(_wParam, _lParam)); }
			// 원본은 itemDoubleClicked 와 itemActivated 를 둘 다 연결해 열기 요청이 두 번 나간다.
			// 첫 통지가 목록을 다시 채우면 두 번째는 대상이 사라진다.
			const std::string sDocumentId = sPressedId;
			const std::uint64_t nStarted = nGeneration;
			if (Events.OpenRequested)
			{
				Events.OpenRequested(sDocumentId);
				if (nStarted == nGeneration) { Events.OpenRequested(sDocumentId); }
			}
			return(0);
		}
		case WM_MOUSEMOVE:
			this->set_tooltip_row(this->row_at(_lParam));
			break;
		case WM_KEYDOWN:
		{
			// 원본 목록은 좌우 키에 반응하지 않는다. LISTBOX 는 가로로 밀 것이 없으면 위아래 키처럼 다룬다.
			if (_wParam == VK_LEFT || _wParam == VK_RIGHT) { return(0); }
			// Qt 는 선택 표시 없는 current 에서 이동한다. LISTBOX 는 선택이 없으면 첫 행을 고르므로
			// current 를 먼저 선택해 두고, 움직이지 않았으면 원본처럼 선택을 남기지 않는다.
			if (!is_move_key(_wParam) || nCurrent < 0 || ::SendMessageW(hList, LB_GETCURSEL, 0, 0) >= 0) { break; }
			const int nFrom = nCurrent;
			::SendMessageW(hList, LB_SETCURSEL, static_cast<WPARAM>(nFrom), 0);
			const LRESULT nResult = ::DefSubclassProc(hList, _uMessage, _wParam, _lParam);
			if (::SendMessageW(hList, LB_GETCURSEL, 0, 0) == nFrom)
			{
				::SendMessageW(hList, LB_SETCURSEL, static_cast<WPARAM>(-1), 0);
			}
			return(nResult);
		}
		default:
			break;
		}
		return(::DefSubclassProc(hList, _uMessage, _wParam, _lParam));
	}

	static LRESULT CALLBACK control_procedure(HWND _hWnd, UINT _uMessage, WPARAM _wParam, LPARAM _lParam,
		UINT_PTR _nId, DWORD_PTR _nReference)
	{
		auto* pState = reinterpret_cast<S_STATE*>(_nReference);
		if (_uMessage == WM_NCDESTROY)
		{
			::RemoveWindowSubclass(_hWnd, &S_STATE::control_procedure, _nId);
			return(::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam));
		}
		if (_uMessage == WM_GETDLGCODE)
		{
			return(::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam) | DLGC_WANTALLKEYS);
		}
		// 펼친 콤보의 Enter/Escape 는 콤보 몫이다. 상태 조회는 이 프로시저로 되돌아오므로 키
		// 메시지에서만 묻는다.
		const auto dropped = [_hWnd, pState]()
		{
			return(_hWnd == pState->hView && ::SendMessageW(_hWnd, CB_GETDROPPEDSTATE, 0, 0) != FALSE);
		};
		if (_uMessage == WM_KEYDOWN && (_wParam == VK_RETURN || _wParam == VK_ESCAPE || _wParam == VK_TAB) &&
			!dropped())
		{
			if (pState->Host.Key) { pState->Host.Key(_hWnd, static_cast<UINT>(_wParam)); return(0); }
			if (_wParam == VK_RETURN && _hWnd == pState->hList) { pState->activate_current(); return(0); }
		}
		if (_uMessage == WM_CHAR && (_wParam == L'\r' || _wParam == VK_ESCAPE || _wParam == L'\t') && !dropped())
		{
			return(0);
		}
		if (_hWnd == pState->hList) { return(pState->on_list_message(_uMessage, _wParam, _lParam)); }
		if (_uMessage == WM_SETFOCUS && pState->Host.Focus)
		{
			const LRESULT nResult = ::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam);
			pState->Host.Focus(_hWnd);
			return(nResult);
		}
		if (_hWnd == pState->hSearch)
		{
			if (_uMessage == WM_CTLCOLORSTATIC && reinterpret_cast<HWND>(_lParam) == pState->hPlaceholder)
			{
				const HDC hDc = reinterpret_cast<HDC>(_wParam);
				::SetTextColor(hDc, ::GetSysColor(COLOR_GRAYTEXT));
				::SetBkColor(hDc, ::GetSysColor(COLOR_WINDOW));
				return(reinterpret_cast<LRESULT>(::GetSysColorBrush(COLOR_WINDOW)));
			}
			// QLineEdit 의 전체 선택.
			if (_uMessage == WM_CHAR && _wParam == 1) { ::SendMessageW(_hWnd, EM_SETSEL, 0, -1); return(0); }
		}
		return(::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam));
	}

	LRESULT on_command(WPARAM _wParam, LPARAM _lParam)
	{
		const UINT nId = LOWORD(_wParam);
		const UINT nCode = HIWORD(_wParam);
		const HWND hFrom = reinterpret_cast<HWND>(_lParam);
		if (hFrom == hSearch && nCode == EN_CHANGE)
		{
			::ShowWindow(hPlaceholder, ::GetWindowTextLengthW(hSearch) == 0 ? SW_SHOWNA : SW_HIDE);
			this->layout();
			this->refresh();
		}
		else if (hFrom == hView)
		{
			// 펼친 목록을 훑는 동안은 반영하지 않고 확정할 때만 반영한다(QComboBox).
			if (nCode == CBN_DROPDOWN) { bViewCancelled = false; }
			else if (nCode == CBN_SELENDCANCEL) { bViewCancelled = true; }
			else if (nCode == CBN_SELCHANGE && !::SendMessageW(hView, CB_GETDROPPEDSTATE, 0, 0))
			{
				this->apply_combo_selection();
			}
			else if (nCode == CBN_CLOSEUP)
			{
				if (bViewCancelled) { ::SendMessageW(hView, CB_SETCURSEL, static_cast<WPARAM>(eView), 0); }
				else { this->apply_combo_selection(); }
				bViewCancelled = false;
			}
		}
		// 누름이 취소되면 LISTBOX 는 새 강조를 남긴 채 LBN_SELCANCEL 만 보낸다.
		else if (hFrom == hList && (nCode == LBN_SELCHANGE || nCode == LBN_SELCANCEL))
		{
			nCurrent = static_cast<int>(::SendMessageW(hList, LB_GETCURSEL, 0, 0));
		}
		else if (nId == shell::IDC_NAVIGATOR_CLEAR && nCode == BN_CLICKED)
		{
			::SetFocus(hSearch);
			::SetWindowTextW(hSearch, L"");
		}
		else if (nCode == BN_CLICKED) { this->invoke(hFrom); }
		return(0);
	}

	void release_window_resources()
	{
		if (hTooltip && ::IsWindow(hTooltip)) { ::DestroyWindow(hTooltip); }
		hTooltip = nullptr;
		if (hFont) { ::DeleteObject(hFont); }
		hFont = nullptr;
		pBrush.Reset();
		pTarget.Reset();
		Summaries.clear();
		Texts.clear();
		nCurrent = -1;
		nTooltipRow = -1;
		hWnd = hTitle = hSearch = hPlaceholder = hClear = hView = hList = nullptr;
		hNew = hRename = hArchive = hTrash = hRestore = hPurge = nullptr;
	}

	static LRESULT CALLBACK window_procedure(HWND _hWnd, UINT _uMessage, WPARAM _wParam, LPARAM _lParam)
	{
		auto* pState = reinterpret_cast<S_STATE*>(::GetWindowLongPtrW(_hWnd, GWLP_USERDATA));
		if (_uMessage == WM_NCCREATE)
		{
			const auto* pCreate = reinterpret_cast<const CREATESTRUCTW*>(_lParam);
			pState = static_cast<S_STATE*>(pCreate->lpCreateParams);
			pState->hWnd = _hWnd;
			::SetWindowLongPtrW(_hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pState));
		}
		if (!pState) { return(::DefWindowProcW(_hWnd, _uMessage, _wParam, _lParam)); }
		switch (_uMessage)
		{
		case WM_SIZE:
			pState->layout();
			return(0);
		case WM_COMMAND:
			return(pState->on_command(_wParam, _lParam));
		case WM_SETFOCUS:
			if (pState->hSearch) { ::SetFocus(pState->hSearch); }
			return(0);
		case WM_MEASUREITEM:
		{
			auto* pMeasure = reinterpret_cast<MEASUREITEMSTRUCT*>(_lParam);
			pMeasure->itemHeight = static_cast<UINT>(pState->item_height_px());
			return(TRUE);
		}
		case WM_DRAWITEM:
		{
			const auto* pDraw = reinterpret_cast<const DRAWITEMSTRUCT*>(_lParam);
			if (pDraw->CtlID != shell::IDC_NAVIGATOR_LIST) { break; }
			pState->draw_item(*pDraw);
			return(TRUE);
		}
		case WM_NCDESTROY:
			::SetWindowLongPtrW(_hWnd, GWLP_USERDATA, 0);
			pState->release_window_resources();
			break;
		default:
			break;
		}
		return(::DefWindowProcW(_hWnd, _uMessage, _wParam, _lParam));
	}
};

C_DOCUMENT_NAVIGATOR::C_DOCUMENT_NAVIGATOR() : m_pState(std::make_unique<S_STATE>()) {}

C_DOCUMENT_NAVIGATOR::~C_DOCUMENT_NAVIGATOR() { this->Destroy(); }

bool C_DOCUMENT_NAVIGATOR::Initialize(HINSTANCE _hInstance, HWND _hParent,
	const shell::S_DOCUMENT_NAVIGATOR_CONTEXT& _Context, const shell::S_DOCUMENT_NAVIGATOR_EVENTS& _Events,
	const shell::S_DOCUMENT_NAVIGATOR_HOST& _Host)
{
	S_STATE& State = *m_pState;
	if (State.hWnd) { return(true); }
	if (!_Context.pDatabase || !_Context.pRepositories || !_Context.pService) { return(false); }
	INITCOMMONCONTROLSEX Controls{ sizeof(Controls), ICC_WIN95_CLASSES };
	::InitCommonControlsEx(&Controls);
	WNDCLASSEXW Class{};
	Class.cbSize = sizeof(Class);
	Class.hInstance = _hInstance;
	Class.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
	Class.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
	Class.lpfnWndProc = &S_STATE::window_procedure;
	Class.lpszClassName = NAVIGATOR_CLASS;
	if (!::RegisterClassExW(&Class) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) { return(false); }
	State.Context = _Context;
	State.Events = _Events;
	State.Host = _Host;
	State.hInstance = _hInstance;
	State.eView = app::E_DOCUMENT_VIEW::Active;
	const UINT nParentDpi = ::GetDpiForWindow(_hParent);
	State.nDpi = nParentDpi != 0 ? nParentDpi : USER_DEFAULT_SCREEN_DPI;
	if (!::CreateWindowExW(WS_EX_CONTROLPARENT, NAVIGATOR_CLASS, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
		0, 0, 10, 10, _hParent, nullptr, _hInstance, &State)) { return(false); }
	if (!State.create_children()) { this->Destroy(); return(false); }
	State.apply_dpi();
	if (!State.refresh()) { this->Destroy(); return(false); }
	State.update_command_visibility();
	return(true);
}

void C_DOCUMENT_NAVIGATOR::Destroy()
{
	if (m_pState->hWnd) { ::DestroyWindow(m_pState->hWnd); }
}

void C_DOCUMENT_NAVIGATOR::UpdateDpi()
{
	if (!m_pState->hWnd) { return; }
	m_pState->apply_dpi();
	m_pState->refresh();
	m_pState->layout();
}

HWND C_DOCUMENT_NAVIGATOR::Hwnd() const noexcept { return(m_pState->hWnd); }
HWND C_DOCUMENT_NAVIGATOR::SearchHwnd() const noexcept { return(m_pState->hSearch); }
HWND C_DOCUMENT_NAVIGATOR::ViewHwnd() const noexcept { return(m_pState->hView); }
HWND C_DOCUMENT_NAVIGATOR::ListHwnd() const noexcept { return(m_pState->hList); }
HWND C_DOCUMENT_NAVIGATOR::TooltipHwnd() const noexcept { return(m_pState->hTooltip); }

HWND C_DOCUMENT_NAVIGATOR::ControlHwnd(UINT _nId) const noexcept
{
	if (!m_pState->hWnd) { return(nullptr); }
	return(::GetDlgItem(m_pState->hWnd, static_cast<int>(_nId)));
}

std::vector<HWND> C_DOCUMENT_NAVIGATOR::TabStops() const
{
	const S_STATE& State = *m_pState;
	std::vector<HWND> Stops;
	for (const HWND hControl : { State.hSearch, State.hView, State.hList, State.hNew, State.hRename,
		State.hArchive, State.hTrash, State.hRestore, State.hPurge })
	{
		if (is_visible_style(hControl)) { Stops.push_back(hControl); }
	}
	return(Stops);
}

int C_DOCUMENT_NAVIGATOR::MinimumWidthPx() const noexcept { return(m_pState->Scale(MINIMUM_WIDTH_DIP)); }

app::E_DOCUMENT_VIEW C_DOCUMENT_NAVIGATOR::CurrentView() const noexcept { return(m_pState->eView); }

void C_DOCUMENT_NAVIGATOR::SetView(app::E_DOCUMENT_VIEW _eView)
{
	if (m_pState->hWnd) { m_pState->set_view(_eView); }
}

std::optional<std::string> C_DOCUMENT_NAVIGATOR::CurrentDocumentId() const { return(m_pState->current_id()); }

std::vector<std::string> C_DOCUMENT_NAVIGATOR::VisibleDocumentIds() const
{
	std::vector<std::string> Ids;
	for (const auto& Summary : m_pState->Summaries) { Ids.push_back(Summary.Document.sId); }
	return(Ids);
}

std::optional<app::S_DOCUMENT_SUMMARY> C_DOCUMENT_NAVIGATOR::Summary(const std::string& _sDocumentId) const
{
	for (const auto& Summary : m_pState->Summaries)
	{
		if (Summary.Document.sId == _sDocumentId) { return(Summary); }
	}
	return(std::nullopt);
}

std::wstring C_DOCUMENT_NAVIGATOR::ItemText(std::size_t _nRow) const
{
	return(_nRow < m_pState->Texts.size() ? m_pState->Texts[_nRow] : std::wstring{});
}

void C_DOCUMENT_NAVIGATOR::ApplyDisplaySettings(const std::wstring& _sTimeFormat, const std::wstring& _sTimeZone)
{
	m_pState->Context.sTimeFormat = _sTimeFormat;
	m_pState->Context.sTimeZone = _sTimeZone;
	if (m_pState->hWnd) { m_pState->refresh(); }
}

bool C_DOCUMENT_NAVIGATOR::Refresh() { return(m_pState->hWnd && m_pState->refresh()); }

shell::S_DOCUMENT_OUTCOME C_DOCUMENT_NAVIGATOR::CreateDocument(const std::optional<std::wstring>& _sTitle)
{
	return(m_pState->create(_sTitle));
}

shell::S_DOCUMENT_OUTCOME C_DOCUMENT_NAVIGATOR::RenameDocument(const std::string& _sDocumentId,
	const std::wstring& _sTitle)
{
	return(m_pState->rename(_sDocumentId, _sTitle));
}

shell::S_DOCUMENT_OUTCOME C_DOCUMENT_NAVIGATOR::ArchiveDocument(const std::string& _sDocumentId)
{
	return(m_pState->archive(_sDocumentId));
}

shell::S_DOCUMENT_OUTCOME C_DOCUMENT_NAVIGATOR::TrashDocument(const std::string& _sDocumentId)
{
	return(m_pState->trash(_sDocumentId));
}

shell::S_DOCUMENT_OUTCOME C_DOCUMENT_NAVIGATOR::RestoreDocument(const std::string& _sDocumentId)
{
	return(m_pState->restore(_sDocumentId));
}

shell::S_DOCUMENT_OUTCOME C_DOCUMENT_NAVIGATOR::UnarchiveDocument(const std::string& _sDocumentId)
{
	return(m_pState->unarchive(_sDocumentId));
}

bool C_DOCUMENT_NAVIGATOR::ActivateCurrent() { return(m_pState->activate_current()); }

bool C_DOCUMENT_NAVIGATOR::InvokeButton(HWND _hButton) { return(m_pState->invoke(_hButton)); }
