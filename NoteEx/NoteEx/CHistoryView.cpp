#include "CHistoryView.h"
#include "CThreadModalGuard.h"

#include <commctrl.h>
#include <richedit.h>

// windows.h 의 CreateEvent 매크로가 repositories.h 의 멤버 이름을 바꾸기 전에 걷는다 -
// 다른 TU(CDocumentPage.cpp)와 같은 순서 계약이다.
#ifdef CreateEvent
#undef CreateEvent
#endif

#include "pynote/core/application/save_coordinator.h"
#include "pynote/core/domain/date_time_formatter.h"
#include "pynote/core/storage/database.h"
#include "pynote/platform/win32_time_zone_resolver.h"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>

#pragma comment(lib, "comctl32")

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;

	constexpr wchar_t VIEW_CLASS[] = L"NoteExHistoryView";
	constexpr UINT WM_HISTORY_SELECTION = WM_APP + 1;
	constexpr UINT WM_HISTORY_DIFF = WM_APP + 2;

	enum : int
	{
		ID_NOTICE = 4101,
		ID_ROLE,
		ID_TABS,
		ID_EVENTS,
		ID_REVISIONS,
		ID_SELECTION,
		ID_RESTORE,
		ID_PREVIEW,
		ID_DIFF,
		ID_PREVIEW_HINT,
		ID_DIFF_HINT
	};

	// 원본 배치 치수(DIP, Qt windows11 스타일 실측): 여백 11, 간격 6, 버튼 줄 24.
	constexpr int MARGIN_DIP = 11;
	constexpr int SPACING_DIP = 6;
	constexpr int ROW_DIP = 24;
	// QTextBrowser 탭 정지 80px = 1200 twips.
	constexpr LONG TAB_STOP_TWIPS = 1200;
	// 다른 프로세스가 클립보드를 잠깐 쥔 경우의 재시도(CCardList 와 같은 값).
	constexpr int CLIPBOARD_ATTEMPTS = 20;
	constexpr DWORD CLIPBOARD_RETRY_MS = 10;

	// 원본 _line_html / _character_html 의 고정색이다. 팔레트와 무관하다.
	constexpr COLORREF DELETE_BACK = RGB(0xff, 0xd7, 0xd5);
	constexpr COLORREF DELETE_TEXT = RGB(0x8b, 0x00, 0x00);
	constexpr COLORREF INSERT_BACK = RGB(0xd8, 0xf5, 0xd0);
	constexpr COLORREF INSERT_TEXT = RGB(0x14, 0x5a, 0x14);

	constexpr wchar_t ROLE_TEXT[] =
		L"실행 취소는 현재 편집 세션만 되돌립니다. 영구 이력 복구는 새 리비전으로 기록됩니다.";
	constexpr wchar_t PICK_TWO_TEXT[] = L"리비전 두 개를 선택하면 줄·글자 단위 차이를 표시합니다.";
	constexpr wchar_t CONFLICT_NOTICE[] =
		L"기준 리비전이 현재 리비전과 달라 저장을 중단했습니다. "
		L"아래에서 현재 확정본과 recovery draft를 비교하세요.";

	std::wstring from_code_page(UINT _uCodePage, DWORD _dwFlags, std::string_view _sText, bool* _pbOk)
	{
		if (_pbOk) { *_pbOk = true; }
		if (_sText.empty()) { return {}; }
		const int nSource = static_cast<int>(_sText.size());
		const int nLength = ::MultiByteToWideChar(_uCodePage, _dwFlags, _sText.data(), nSource, nullptr, 0);
		if (nLength <= 0)
		{
			if (_pbOk) { *_pbOk = false; }
			return {};
		}
		std::wstring sResult(static_cast<std::size_t>(nLength), L'\0');
		::MultiByteToWideChar(_uCodePage, _dwFlags, _sText.data(), nSource, sResult.data(), nLength);
		return(sResult);
	}

	std::wstring from_utf8(std::string_view _sText)
	{
		return(from_code_page(CP_UTF8, 0, _sText, nullptr));
	}

	// core 의 좁은 리터럴 오류 문구는 CP949 이고 SQLite 문구는 UTF-8 이다.
	std::wstring from_message(std::string_view _sText)
	{
		bool bOk = false;
		std::wstring sResult = from_code_page(CP_UTF8, MB_ERR_INVALID_CHARS, _sText, &bOk);
		return(bOk ? sResult : from_code_page(949, 0, _sText, nullptr));
	}

	bool is_break(wchar_t _ch) noexcept
	{
		return(_ch == L'\r' || _ch == L'\n' || _ch == 0x2028 || _ch == 0x2029);
	}

	// RichEdit 은 VT/FF 를 줄·쪽 나눔으로 그리고 NUL 에서 문자열이 끊긴다. 원본 화면에서는
	// 셋 다 보이지 않는 글자다.
	wchar_t visible_char(wchar_t _ch) noexcept
	{
		return(_ch == 0 || _ch == 0x0B || _ch == 0x0C ? static_cast<wchar_t>(0x200B) : _ch);
	}

	// Qt HTML <pre> 해석: CR·LF·U+2028·U+2029 가 각각 줄바꿈 하나다(CRLF 는 둘).
	void append_pre(std::wstring& _sOut, std::string_view _sUtf8)
	{
		for (const wchar_t ch : from_utf8(_sUtf8)) { _sOut += is_break(ch) ? L'\r' : visible_char(ch); }
	}

	// QTextBrowser.setPlainText: CRLF 는 줄바꿈 하나다.
	std::wstring plain_text(std::wstring_view _sText)
	{
		std::wstring sResult;
		sResult.reserve(_sText.size());
		for (std::size_t i = 0; i < _sText.size(); ++i)
		{
			const wchar_t ch = _sText[i];
			if (ch == L'\r' && i + 1 < _sText.size() && _sText[i + 1] == L'\n') { continue; }
			sResult += is_break(ch) ? L'\r' : visible_char(ch);
		}
		return(sResult);
	}

	const wchar_t* event_name(domain::E_EVENT_TYPE _eType) noexcept
	{
		switch (_eType)
		{
		case domain::E_EVENT_TYPE::Create: return(L"생성");
		case domain::E_EVENT_TYPE::Update: return(L"수정");
		case domain::E_EVENT_TYPE::Move: return(L"이동");
		case domain::E_EVENT_TYPE::Split: return(L"분할");
		case domain::E_EVENT_TYPE::Merge: return(L"병합");
		case domain::E_EVENT_TYPE::Delete: return(L"삭제");
		default: return(L"복구");
		}
	}

	const wchar_t* event_source_name(domain::E_EVENT_SOURCE _eSource) noexcept
	{
		switch (_eSource)
		{
		case domain::E_EVENT_SOURCE::Typing: return(L"직접 입력");
		case domain::E_EVENT_SOURCE::Paste: return(L"붙여넣기");
		case domain::E_EVENT_SOURCE::Import: return(L"가져오기");
		case domain::E_EVENT_SOURCE::Mixed: return(L"혼합");
		case domain::E_EVENT_SOURCE::Edit: return(L"편집");
		case domain::E_EVENT_SOURCE::Restore: return(L"복구");
		default: return(L"시스템");
		}
	}

	const wchar_t* revision_source_name(domain::E_REVISION_SOURCE _eSource) noexcept
	{
		switch (_eSource)
		{
		case domain::E_REVISION_SOURCE::Edit: return(L"편집");
		case domain::E_REVISION_SOURCE::Restore: return(L"복구");
		case domain::E_REVISION_SOURCE::Split: return(L"분할");
		default: return(L"병합");
		}
	}

	std::wstring window_text(HWND _hWnd)
	{
		const int nLength = ::GetWindowTextLengthW(_hWnd);
		std::wstring sText(static_cast<std::size_t>(nLength) + 1, L'\0');
		const int nCopied = ::GetWindowTextW(_hWnd, sText.data(), nLength + 1);
		sText.resize(static_cast<std::size_t>(nCopied));
		return(sText);
	}

	std::wstring item_text(HWND _hList, int _nItem)
	{
		std::wstring sText(1024, L'\0');
		LVITEMW Item{};
		Item.cchTextMax = static_cast<int>(sText.size());
		Item.pszText = sText.data();
		const LRESULT nCopied = ::SendMessageW(_hList, LVM_GETITEMTEXTW,
			static_cast<WPARAM>(_nItem), reinterpret_cast<LPARAM>(&Item));
		sText.resize(static_cast<std::size_t>(nCopied));
		return(sText);
	}

	void insert_item(HWND _hList, int _nIndex, const std::wstring& _sText)
	{
		LVITEMW Item{};
		Item.mask = LVIF_TEXT;
		Item.iItem = _nIndex;
		Item.pszText = const_cast<LPWSTR>(_sText.c_str());
		::SendMessageW(_hList, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&Item));
	}

	void copy_to_clipboard(HWND _hOwner, const std::wstring& _sText)
	{
		bool bOpen = false;
		for (int nAttempt = 0; nAttempt < CLIPBOARD_ATTEMPTS && !bOpen; ++nAttempt)
		{
			bOpen = ::OpenClipboard(_hOwner) != FALSE;
			if (!bOpen) { ::Sleep(CLIPBOARD_RETRY_MS); }
		}
		if (!bOpen) { return; }
		::EmptyClipboard();
		const SIZE_T nBytes = (_sText.size() + 1) * sizeof(wchar_t);
		if (HGLOBAL hText = ::GlobalAlloc(GMEM_MOVEABLE, nBytes))
		{
			if (void* pText = ::GlobalLock(hText))
			{
				std::copy_n(_sText.c_str(), _sText.size() + 1, static_cast<wchar_t*>(pText));
				::GlobalUnlock(hText);
				if (!::SetClipboardData(CF_UNICODETEXT, hText)) { ::GlobalFree(hText); }
			}
			else { ::GlobalFree(hText); }
		}
		::CloseClipboard();
	}

	// Esc 훅이 답할 확인 상자다. 훅을 건 뒤 처음 생기는 대화 상자를 기록한다.
	thread_local HWND t_hConfirmBox = nullptr;

	LRESULT CALLBACK remember_confirm_box(int _nCode, WPARAM _wParam, LPARAM _lParam)
	{
		if (_nCode == HCBT_CREATEWND && !t_hConfirmBox)
		{
			const HWND hWnd = reinterpret_cast<HWND>(_wParam);
			wchar_t szClass[16]{};
			::GetClassNameW(hWnd, szClass, 16);
			if (std::wstring_view(szClass) == L"#32770") { t_hConfirmBox = hWnd; }
		}
		return(::CallNextHookEx(nullptr, _nCode, _wParam, _lParam));
	}

	// MB_YESNO 는 Esc 를 무시한다. 원본 QMessageBox 는 Esc 를 [아니오]로 닫는다.
	LRESULT CALLBACK escape_answers_no(int _nCode, WPARAM _wParam, LPARAM _lParam)
	{
		if (_nCode == MSGF_DIALOGBOX)
		{
			const auto* pMessage = reinterpret_cast<const MSG*>(_lParam);
			if (pMessage->message == WM_KEYDOWN && pMessage->wParam == VK_ESCAPE && t_hConfirmBox &&
				::GetAncestor(pMessage->hwnd, GA_ROOT) == t_hConfirmBox)
			{
				::PostMessageW(t_hConfirmBox, WM_COMMAND, IDNO, 0);
				return(1);
			}
		}
		return(::CallNextHookEx(nullptr, _nCode, _wParam, _lParam));
	}
}

S_HISTORY_PALETTE LightHistoryPalette() noexcept
{
	return(S_HISTORY_PALETTE{ RGB(0xf3, 0xf3, 0xf3), RGB(0, 0, 0), RGB(0xff, 0xff, 0xff),
		RGB(0, 0, 0), RGB(0x80, 0x80, 0x80) });
}

S_HISTORY_PALETTE DarkHistoryPalette() noexcept
{
	return(S_HISTORY_PALETTE{ RGB(0x1e, 0x1e, 0x1e), RGB(0xff, 0xff, 0xff), RGB(0x2d, 0x2d, 0x2d),
		RGB(0xff, 0xff, 0xff), RGB(0x9a, 0x9a, 0x9a) });
}

S_HISTORY_PALETTE SystemHistoryPalette() noexcept
{
	return(S_HISTORY_PALETTE{ ::GetSysColor(COLOR_BTNFACE), ::GetSysColor(COLOR_BTNTEXT),
		::GetSysColor(COLOR_WINDOW), ::GetSysColor(COLOR_WINDOWTEXT), ::GetSysColor(COLOR_GRAYTEXT) });
}

std::function<bool(HWND, const std::wstring&, const std::wstring&)> MakeHistoryRestoreConfirm()
{
	return([](HWND _hOwner, const std::wstring& _sTitle, const std::wstring& _sText) {
		const C_THREAD_MODAL_GUARD Guard(_hOwner);
		const HWND hOuterBox = std::exchange(t_hConfirmBox, nullptr);
		const HHOOK hRemember = ::SetWindowsHookExW(WH_CBT, &remember_confirm_box, nullptr,
			::GetCurrentThreadId());
		const HHOOK hEscape = ::SetWindowsHookExW(WH_MSGFILTER, &escape_answers_no, nullptr,
			::GetCurrentThreadId());
		const int nChoice = ::MessageBoxW(_hOwner, _sText.c_str(), _sTitle.c_str(),
			MB_YESNO | MB_ICONQUESTION);
		if (hEscape) { ::UnhookWindowsHookEx(hEscape); }
		if (hRemember) { ::UnhookWindowsHookEx(hRemember); }
		t_hConfirmBox = hOuterBox;
		return(nChoice == IDYES);
	});
}

std::function<void(HWND, const std::wstring&, const std::wstring&)> MakeHistoryFailureNotice()
{
	return([](HWND _hOwner, const std::wstring& _sTitle, const std::wstring& _sText) {
		const C_THREAD_MODAL_GUARD Guard(_hOwner);
		::MessageBoxW(_hOwner, _sText.c_str(), _sTitle.c_str(), MB_OK | MB_ICONERROR);
	});
}

// 원본 ThreadPoolExecutor(max_workers=1). 창이 닫혀도 기다리지 않는다(shutdown(wait=False)).
// CEILING: 계산 중인 diff 는 창이 사라진 뒤에도 끝까지 돈다(원본 동일). 대기 작업은 최신
// 한 건만 둔다 - 밀려난 결과는 원본도 버린다. 취소가 필요하면 DiffText 에 중단 토큰을 넣는다.
struct C_HISTORY_VIEW::S_DIFF_WORKER
{
	struct S_JOB
	{
		std::uint64_t nGeneration{ 0 };
		std::string sBefore;
		std::string sAfter;
	};
	struct S_DONE
	{
		std::uint64_t nGeneration{ 0 };
		domain::S_TEXT_DIFF Diff{};
		bool bFailed{ false };
		std::wstring sError;
	};

	std::mutex Mutex;
	std::condition_variable Wake;
	std::optional<S_JOB> Next;
	std::vector<S_DONE> Done;
	DiffFunction Diff;
	HWND hNotify{ nullptr };
	bool bStop{ false };

	static void Run(std::shared_ptr<S_DIFF_WORKER> _pSelf)
	{
		for (;;)
		{
			S_JOB Job;
			DiffFunction Compute;
			{
				std::unique_lock Lock(_pSelf->Mutex);
				_pSelf->Wake.wait(Lock, [&] { return(_pSelf->bStop || _pSelf->Next.has_value()); });
				if (_pSelf->bStop) { return; }
				Job = std::move(*_pSelf->Next);
				_pSelf->Next.reset();
				Compute = _pSelf->Diff;
			}
			S_DONE Result;
			Result.nGeneration = Job.nGeneration;
			try { Result.Diff = Compute(Job.sBefore, Job.sAfter); }
			catch (const std::exception& _Error)
			{
				Result.bFailed = true;
				Result.sError = from_message(_Error.what());
			}
			const std::lock_guard Lock(_pSelf->Mutex);
			if (_pSelf->bStop) { return; }
			_pSelf->Done.push_back(std::move(Result));
			if (_pSelf->hNotify) { ::PostMessageW(_pSelf->hNotify, WM_HISTORY_DIFF, 0, 0); }
		}
	}
};

C_HISTORY_VIEW::C_HISTORY_VIEW()
	: m_TimeZone(pynote::platform::MakeWin32SystemTimeZoneResolver()),
	  m_DiffFunction([](const std::string& _sBefore, const std::string& _sAfter) {
		  return(domain::DiffText(_sBefore, _sAfter));
	  })
{
}

C_HISTORY_VIEW::~C_HISTORY_VIEW()
{
	this->Destroy();
	if (m_hFont) { ::DeleteObject(m_hFont); }
	if (m_hWindowBrush) { ::DeleteObject(m_hWindowBrush); }
	if (m_hBaseBrush) { ::DeleteObject(m_hBaseBrush); }
	if (m_hRichModule) { ::FreeLibrary(m_hRichModule); }
}

bool C_HISTORY_VIEW::Create(HINSTANCE _hInstance, HWND _hParent,
	app::C_HISTORY_SERVICE& _Service, storage::C_DATABASE& _Database)
{
	if (m_hWnd) { return(true); }
	if (!::IsWindow(_hParent)) { return(false); }
	m_hInstance = _hInstance;
	m_pService = &_Service;
	m_pDatabase = &_Database;

	INITCOMMONCONTROLSEX Controls{ sizeof(Controls), ICC_LISTVIEW_CLASSES | ICC_TAB_CLASSES };
	::InitCommonControlsEx(&Controls);
	if (!m_hRichModule) { m_hRichModule = ::LoadLibraryW(L"Msftedit.dll"); }
	if (!m_hRichModule) { return(false); }

	WNDCLASSEXW Class{};
	Class.cbSize = sizeof(Class);
	Class.hInstance = _hInstance;
	Class.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
	Class.lpfnWndProc = &C_HISTORY_VIEW::WindowProcedure;
	Class.lpszClassName = VIEW_CLASS;
	if (!::RegisterClassExW(&Class) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) { return(false); }
	::CreateWindowExW(WS_EX_CONTROLPARENT, VIEW_CLASS, L"", WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
		0, 0, 0, 0, _hParent, nullptr, _hInstance, this);
	if (!m_hWnd) { return(false); }

	const auto create = [&](DWORD _dwExStyle, const wchar_t* _pszClass, const wchar_t* _pszText,
		DWORD _dwStyle, int _nId) {
		return(::CreateWindowExW(_dwExStyle, _pszClass, _pszText, WS_CHILD | WS_CLIPSIBLINGS | _dwStyle,
			0, 0, 0, 0, m_hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(_nId)), _hInstance, nullptr));
	};
	constexpr DWORD LIST_STYLE = WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_NOCOLUMNHEADER | LVS_SHOWSELALWAYS;
	constexpr DWORD RICH_STYLE =
		WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_NOHIDESEL;

	m_hNotice = create(0, L"STATIC", CONFLICT_NOTICE, SS_LEFT | SS_NOPREFIX, ID_NOTICE);
	m_hRole = create(0, L"STATIC", ROLE_TEXT, WS_VISIBLE | SS_LEFT | SS_NOPREFIX, ID_ROLE);
	m_hTab = create(0, WC_TABCONTROLW, L"", WS_VISIBLE | WS_TABSTOP, ID_TABS);
	m_hEvents = create(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"", LIST_STYLE | LVS_SINGLESEL, ID_EVENTS);
	m_hRevisions = create(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"", LIST_STYLE & ~WS_VISIBLE, ID_REVISIONS);
	m_hSelection = create(0, L"STATIC", L"이벤트 또는 리비전을 선택하세요.",
		WS_VISIBLE | SS_LEFTNOWORDWRAP | SS_NOPREFIX | SS_CENTERIMAGE, ID_SELECTION);
	m_hRestore = create(0, L"BUTTON", L"선택 리비전 복구",
		WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON | WS_DISABLED, ID_RESTORE);
	m_hPreview = create(WS_EX_CLIENTEDGE, MSFTEDIT_CLASS, L"", RICH_STYLE, ID_PREVIEW);
	m_hDiff = create(WS_EX_CLIENTEDGE, MSFTEDIT_CLASS, L"", RICH_STYLE, ID_DIFF);
	m_hPreviewHint = create(0, L"STATIC", L"선택한 리비전의 전체 문자열 미리보기",
		WS_VISIBLE | SS_LEFT | SS_NOPREFIX, ID_PREVIEW_HINT);
	m_hDiffHint = create(0, L"STATIC", L"두 리비전을 선택하면 차이를 표시합니다.",
		WS_VISIBLE | SS_LEFT | SS_NOPREFIX, ID_DIFF_HINT);
	if (!m_hNotice || !m_hRole || !m_hTab || !m_hEvents || !m_hRevisions || !m_hSelection ||
		!m_hRestore || !m_hPreview || !m_hDiff || !m_hPreviewHint || !m_hDiffHint)
	{
		this->Destroy();
		return(false);
	}

	for (const wchar_t* pszTitle : { L"문서 이벤트", L"카드 리비전" })
	{
		TCITEMW Tab{};
		Tab.mask = TCIF_TEXT;
		Tab.pszText = const_cast<LPWSTR>(pszTitle);
		::SendMessageW(m_hTab, TCM_INSERTITEMW, static_cast<WPARAM>(TabCtrl_GetItemCount(m_hTab)),
			reinterpret_cast<LPARAM>(&Tab));
	}
	for (const HWND hList : { m_hEvents, m_hRevisions })
	{
		ListView_SetExtendedListViewStyle(hList, LVS_EX_FULLROWSELECT);
		LVCOLUMNW Column{};
		Column.mask = LVCF_WIDTH;
		Column.cx = 100;
		::SendMessageW(hList, LVM_INSERTCOLUMNW, 0, reinterpret_cast<LPARAM>(&Column));
		::SetWindowSubclass(hList, &C_HISTORY_VIEW::ListSubclass, 1, reinterpret_cast<DWORD_PTR>(this));
		::SetWindowPos(hList, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
	for (const HWND hRich : { m_hPreview, m_hDiff })
	{
		::SendMessageW(hRich, EM_SETEVENTMASK, 0, 0);
		::SendMessageW(hRich, EM_EXLIMITTEXT, 0, 0x7FFFFFFE);
		::SendMessageW(hRich, EM_SETUNDOLIMIT, 0, 0);
	}
	for (const HWND hHint : { m_hPreviewHint, m_hDiffHint })
	{
		::SetWindowPos(hHint, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
	m_nDpi = ::GetDpiForWindow(m_hWnd);
	this->apply_fonts_();
	this->apply_colors_();
	return(true);
}

void C_HISTORY_VIEW::Destroy()
{
	// 목록이 사라지며 내는 상태 통지로 조회가 돌지 않게 한다.
	m_bSuppress = true;
	if (m_hWnd) { ::DestroyWindow(m_hWnd); }
	m_hWnd = nullptr;
	m_bSuppress = false;
}

void C_HISTORY_VIEW::SetDiffFunction(DiffFunction _Diff)
{
	m_DiffFunction = std::move(_Diff);
	if (m_pWorker)
	{
		const std::lock_guard Lock(m_pWorker->Mutex);
		m_pWorker->Diff = m_DiffFunction;
	}
}

void C_HISTORY_VIEW::SetTimeZoneResolver(domain::SystemTimeZoneResolver _Resolver)
{
	m_TimeZone = domain::C_TIME_ZONE_RESOLVER(std::move(_Resolver));
}

std::wstring C_HISTORY_VIEW::format_time_(std::int64_t _nEpochUs) const
{
	// 원본 datetime.fromtimestamp: 카드 목록 표시 설정과 무관하게 항상 시스템 현지 시각이다.
	const domain::S_TIME_ZONE_RESOLUTION Resolution = m_TimeZone.Resolve("system", _nEpochUs);
	if (!Resolution.bValid) { return {}; }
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
	return(from_utf8(domain::FormatDateTime(View, "yyyy-MM-dd HH:mm:ss")));
}

std::wstring C_HISTORY_VIEW::event_text_(const domain::S_EDIT_EVENT& _Event) const
{
	const std::wstring sCard = _Event.sCardId ? L"카드 " + from_utf8(*_Event.sCardId) : std::wstring(L"문서");
	return(this->format_time_(_Event.nOccurredAtUs) + L"  " + sCard + L" " +
		event_name(_Event.eEventType) + L" · " + event_source_name(_Event.eSource));
}

std::wstring C_HISTORY_VIEW::database_error_() const
{
	return(from_message(m_pDatabase->LastError()));
}

bool C_HISTORY_VIEW::SetDocument(const std::string& _sDocumentId)
{
	if (!m_hWnd) { return(false); }
	this->flush_selection_();
	m_sDocumentId = _sDocumentId;
	std::vector<domain::S_EDIT_EVENT> Events;
	if (m_pService->ListDocumentEvents(_sDocumentId, &Events) != app::E_HISTORY_RESULT::Ok) { return(false); }
	m_bSuppress = true;
	::SendMessageW(m_hEvents, LVM_DELETEALLITEMS, 0, 0);
	m_Events = std::move(Events);
	for (std::size_t i = 0; i < m_Events.size(); ++i)
	{
		insert_item(m_hEvents, static_cast<int>(i), this->event_text_(m_Events[i]));
	}
	m_bSuppress = false;
	m_nEventsWidest = this->widest_row_(m_hEvents);
	this->update_columns_();
	return(true);
}

bool C_HISTORY_VIEW::SetCard(const std::string& _sCardId)
{
	if (!m_hWnd) { return(false); }
	this->flush_selection_();
	m_sCardId = _sCardId;
	std::vector<domain::S_CARD_REVISION> Revisions;
	if (m_pService->ListCardRevisions(_sCardId, &Revisions) != app::E_HISTORY_RESULT::Ok) { return(false); }
	m_bSuppress = true;
	::SendMessageW(m_hRevisions, LVM_DELETEALLITEMS, 0, 0);
	m_Revisions = std::move(Revisions);
	for (std::size_t i = 0; i < m_Revisions.size(); ++i)
	{
		const domain::S_CARD_REVISION& Revision = m_Revisions[i];
		insert_item(m_hRevisions, static_cast<int>(i), std::wstring(i == 0 ? L"현재 · " : L"") + L"r" +
			std::to_wstring(Revision.nEventSeq) + L" · " + revision_source_name(Revision.eSource) + L" · " +
			this->format_time_(Revision.nCreatedAtUs));
	}
	if (!m_Revisions.empty())
	{
		ListView_SetItemState(m_hRevisions, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
		ListView_EnsureVisible(m_hRevisions, 0, FALSE);
	}
	m_bSuppress = false;
	this->apply_selection_();
	m_nRevisionsWidest = this->widest_row_(m_hRevisions);
	this->update_columns_();
	return(true);
}

void C_HISTORY_VIEW::SetPendingCard(const std::string& _sCardId)
{
	m_sCardId = _sCardId;
}

bool C_HISTORY_VIEW::Refresh()
{
	if (m_sDocumentId && !this->SetDocument(std::string(*m_sDocumentId))) { return(false); }
	if (m_sCardId && !this->SetCard(std::string(*m_sCardId))) { return(false); }
	return(true);
}

void C_HISTORY_VIEW::ShowSaveConflict(const app::S_SAVE_CONFLICT& _Conflict)
{
	if (!m_hWnd) { return; }
	this->flush_selection_();
	// 원본은 카드 조회가 던지면 화면을 더 바꾸지 않는다.
	if (m_sCardId != std::optional<std::string>(_Conflict.sCardId) && !this->SetCard(_Conflict.sCardId)) { return; }
	this->SetActiveTab(TAB_REVISIONS);
	m_bNoticeVisible = true;
	::ShowWindow(m_hNotice, SW_SHOW);
	this->layout_();
	const auto or_none = [](const std::optional<std::string>& _sId) {
		return(_sId && !_sId->empty() ? from_utf8(*_sId) : std::wstring(L"없음"));
	};
	this->set_text_(m_hSelection, L"draft 기준: " + or_none(_Conflict.sBaseRevisionId) +
		L" · 현재: " + or_none(_Conflict.sCurrentRevisionId));
	m_Preview = S_RENDER{ plain_text(L"[draft 기준 리비전]\n" + from_utf8(_Conflict.sBaseText) +
		L"\n\n[현재 확정본]\n" + from_utf8(_Conflict.sCommittedText)), {} };
	this->render_(m_hPreview, m_Preview, m_hPreviewHint);
	this->set_restore_enabled_(false);
	this->request_diff_(_Conflict.sCommittedText, _Conflict.sDraftText);
}

bool C_HISTORY_VIEW::RestoreSelected(app::S_RESTORE_RESULT* _pOut, std::wstring* _pError)
{
	const auto fail = [&](std::wstring _sMessage) {
		if (_pError) { *_pError = std::move(_sMessage); }
		return(false);
	};
	if (!m_hWnd || !m_sCardId) { return(fail(L"복구할 카드가 선택되지 않았습니다.")); }
	const int nCurrent = ListView_GetNextItem(m_hRevisions, -1, LVNI_FOCUSED);
	if (nCurrent < 0 || static_cast<std::size_t>(nCurrent) >= m_Revisions.size())
	{
		return(fail(L"복구할 리비전이 선택되지 않았습니다."));
	}
	// 사전 점검의 자동 저장이 목록을 다시 읽어도 대상은 지금 고른 리비전이다.
	const std::string sRevisionId = m_Revisions[static_cast<std::size_t>(nCurrent)].sId;
	if (m_Preflight && !m_Preflight()) { return(fail(L"계속 편집을 선택해 이력 복구를 취소했습니다.")); }
	app::S_RESTORE_RESULT Result;
	const app::E_HISTORY_RESULT eResult = m_pService->Restore(*m_sCardId, sRevisionId, &Result);
	if (eResult != app::E_HISTORY_RESULT::Ok)
	{
		std::wstring sMessage = this->database_error_();
		// 원본의 KeyError 는 str() 이 따옴표를 붙인다.
		if (eResult == app::E_HISTORY_RESULT::NotFound) { sMessage = L"'" + sMessage + L"'"; }
		return(fail(std::move(sMessage)));
	}
	m_bNoticeVisible = false;
	::ShowWindow(m_hNotice, SW_HIDE);
	this->layout_();
	// 원본은 갱신이 던지면 card_restored 를 내지 않고 복구 실패를 알린다(커밋은 남는다).
	if (!this->Refresh()) { return(fail(this->database_error_())); }
	if (_pOut) { *_pOut = Result; }
	if (const CardRestored Callback = m_CardRestored) { Callback(Result.Card); }
	return(true);
}

void C_HISTORY_VIEW::ConfirmAndRestore()
{
	if (!m_hWnd || !m_Confirm) { return; }
	const HWND hOwner = ::GetAncestor(m_hWnd, GA_ROOT);
	// 확인 상자가 도는 동안 창이 닫혔으면 아무것도 하지 않는다.
	if (!m_Confirm(hOwner, L"과거 리비전 복구", L"현재 상태를 보존하고 선택한 본문을 새 리비전으로 복구할까요?") ||
		!m_hWnd)
	{
		return;
	}
	std::wstring sError;
	if (this->RestoreSelected(nullptr, &sError)) { return; }
	::OutputDebugStringW((L"이력 화면에서 카드 복구에 실패했습니다: " + sError + L"\n").c_str());
	if (m_RestoreFailed) { m_RestoreFailed(sError); }
	if (m_FailureNotice) { m_FailureNotice(hOwner, L"복구 실패", sError); }
}

void C_HISTORY_VIEW::flush_selection_()
{
	if (m_bSelectionPending) { this->apply_selection_(); }
}

// 원본 _revision_selection_changed.
void C_HISTORY_VIEW::apply_selection_()
{
	m_bSelectionPending = false;
	const auto valid = [this](int _nIndex) {
		return(_nIndex >= 0 && static_cast<std::size_t>(_nIndex) < m_Revisions.size());
	};
	const int nCurrent = ListView_GetNextItem(m_hRevisions, -1, LVNI_FOCUSED);
	const domain::S_CARD_REVISION* pCurrent =
		valid(nCurrent) ? &m_Revisions[static_cast<std::size_t>(nCurrent)] : nullptr;
	if (pCurrent) { this->set_preview_(pCurrent->sBody); }

	std::optional<std::string> sLatest;
	if (m_sCardId)
	{
		std::vector<domain::S_CARD_REVISION> Latest;
		if (m_pService->ListCardRevisions(*m_sCardId, &Latest) != app::E_HISTORY_RESULT::Ok) { return; }
		if (!Latest.empty()) { sLatest = Latest.front().sId; }
	}
	this->set_restore_enabled_(pCurrent && sLatest && pCurrent->sId != *sLatest);

	std::vector<const domain::S_CARD_REVISION*> Selected;
	for (int i = ListView_GetNextItem(m_hRevisions, -1, LVNI_SELECTED); valid(i);
		i = ListView_GetNextItem(m_hRevisions, i, LVNI_SELECTED))
	{
		Selected.push_back(&m_Revisions[static_cast<std::size_t>(i)]);
		if (Selected.size() > 2) { break; }
	}
	if (Selected.size() != 2)
	{
		this->set_text_(m_hSelection, PICK_TWO_TEXT);
		this->clear_diff_();
		return;
	}
	if (Selected[0]->nEventSeq > Selected[1]->nEventSeq) { std::swap(Selected[0], Selected[1]); }
	this->set_text_(m_hSelection, L"r" + std::to_wstring(Selected[0]->nEventSeq) + L" → r" +
		std::to_wstring(Selected[1]->nEventSeq));
	this->request_diff_(Selected[0]->sBody, Selected[1]->sBody);
}

// 원본 _event_selected. 복구 버튼과 리비전 목록은 건드리지 않는다.
void C_HISTORY_VIEW::event_selected_(int _nIndex)
{
	if (_nIndex < 0 || static_cast<std::size_t>(_nIndex) >= m_Events.size()) { return; }
	this->flush_selection_();
	const domain::S_EDIT_EVENT Event = m_Events[static_cast<std::size_t>(_nIndex)];
	this->set_text_(m_hSelection, this->event_text_(Event));
	if (!Event.sCardId)
	{
		this->set_preview_(Event.sDetailsJson);
		this->clear_diff_();
		return;
	}
	std::vector<domain::S_CARD_REVISION> Revisions;
	if (m_pService->ListCardRevisions(*Event.sCardId, &Revisions) != app::E_HISTORY_RESULT::Ok) { return; }
	const auto it = std::find_if(Revisions.begin(), Revisions.end(), [&](const domain::S_CARD_REVISION& _Revision) {
		return(Event.nEventSeq && _Revision.nEventSeq == *Event.nEventSeq);
	});
	if (it == Revisions.end())
	{
		this->set_preview_(Event.sDetailsJson);
		this->clear_diff_();
		return;
	}
	this->set_preview_(it->sBody);
	std::string sParentBody;
	if (it->sParentRevisionId)
	{
		domain::S_CARD_REVISION Parent;
		if (m_pService->GetRevision(*it->sParentRevisionId, &Parent) != app::E_HISTORY_RESULT::Ok) { return; }
		sParentBody = std::move(Parent.sBody);
	}
	this->request_diff_(sParentBody, it->sBody);
}

void C_HISTORY_VIEW::set_restore_enabled_(bool _bEnabled)
{
	const bool bFocused = ::GetFocus() == m_hRestore;
	::EnableWindow(m_hRestore, _bEnabled ? TRUE : FALSE);
	// Qt 는 포커스를 가진 위젯이 꺼지면 다음 위젯(미리보기)으로 옮긴다.
	if (!_bEnabled && bFocused) { ::SetFocus(m_hPreview); }
}

void C_HISTORY_VIEW::set_text_(HWND _hControl, const std::wstring& _sText)
{
	::SetWindowTextW(_hControl, _sText.c_str());
}

void C_HISTORY_VIEW::set_preview_(const std::string& _sUtf8)
{
	m_Preview = S_RENDER{ plain_text(from_utf8(_sUtf8)), {} };
	this->render_(m_hPreview, m_Preview, m_hPreviewHint);
}

// 원본 diff_browser.clear() 는 세대를 올리지 않는다 - 계산 중이던 결과는 뒤에 다시 나타난다.
void C_HISTORY_VIEW::clear_diff_()
{
	this->set_diff_(S_RENDER{});
}

void C_HISTORY_VIEW::set_diff_(S_RENDER _Content)
{
	m_Diff = std::move(_Content);
	this->render_(m_hDiff, m_Diff, m_hDiffHint);
}

// 원본 _diff_html: 마크업이 아니라 글자와 색 구간을 직접 만든다. 본문은 해석되지 않는다.
void C_HISTORY_VIEW::show_diff_(const domain::S_TEXT_DIFF& _Diff)
{
	S_RENDER Content;
	std::wstring& sText = Content.sText;
	const auto position = [&] { return(static_cast<LONG>(sText.size())); };
	// 맞붙은 같은 색 구간은 하나로 모은다(통째로 붙여 넣은 본문이 서식 호출 한 번이 된다).
	// CEILING: 구간마다 서식 호출 약 0.15ms 라 흩어진 변경이 수만 개면 초 단위로 멈춘다.
	// 그때는 RTF 로 한 번에 넣는다.
	const auto paint = [&](const S_SPAN& _Span) {
		if (!Content.Spans.empty())
		{
			S_SPAN& Last = Content.Spans.back();
			if (Last.nEnd == _Span.nStart && Last.nBack == _Span.nBack && Last.bHasText == _Span.bHasText &&
				Last.nTextColor == _Span.nTextColor)
			{
				Last.nEnd = _Span.nEnd;
				return;
			}
		}
		Content.Spans.push_back(_Span);
	};
	const auto characters = [&](const std::vector<domain::S_CHARACTER_DIFF>& _Changes, bool _bBefore) {
		for (const domain::S_CHARACTER_DIFF& Change : _Changes)
		{
			const std::string& sPiece = _bBefore ? Change.sBefore : Change.sAfter;
			if (sPiece.empty()) { continue; }
			const bool bChanged = Change.eTag == domain::E_DIFF_TAG::Replace ||
				Change.eTag == (_bBefore ? domain::E_DIFF_TAG::Delete : domain::E_DIFF_TAG::Insert);
			const LONG nStart = position();
			append_pre(sText, sPiece);
			if (bChanged)
			{
				paint({ nStart, position(), _bBefore ? DELETE_BACK : INSERT_BACK, false, 0 });
			}
		}
	};
	for (const domain::S_LINE_DIFF& Line : _Diff.Lines)
	{
		const LONG nStart = position();
		switch (Line.eTag)
		{
		case domain::E_DIFF_TAG::Equal:
			sText += L"  ";
			append_pre(sText, Line.sAfter);
			break;
		case domain::E_DIFF_TAG::Delete:
			sText += L"- ";
			append_pre(sText, Line.sBefore);
			paint({ nStart, position(), DELETE_BACK, true, DELETE_TEXT });
			break;
		case domain::E_DIFF_TAG::Insert:
			sText += L"+ ";
			append_pre(sText, Line.sAfter);
			paint({ nStart, position(), INSERT_BACK, true, INSERT_TEXT });
			break;
		default:
			sText += L"- ";
			characters(Line.Characters, true);
			sText += L"+ ";
			characters(Line.Characters, false);
			break;
		}
	}
	// 원본 <pre> 해석은 마지막 줄바꿈 하나를 버린다. 색 구간 안에 든 줄바꿈은 남는다.
	if (!_Diff.Lines.empty())
	{
		const domain::S_LINE_DIFF& Last = _Diff.Lines.back();
		const std::string& sLast = Last.eTag == domain::E_DIFF_TAG::Delete ? Last.sBefore : Last.sAfter;
		if (sLast.ends_with('\n') && !sText.empty() &&
			(Content.Spans.empty() || Content.Spans.back().nEnd != position()))
		{
			sText.pop_back();
		}
	}
	this->set_diff_(std::move(Content));
}

void C_HISTORY_VIEW::request_diff_(const std::string& _sBefore, const std::string& _sAfter)
{
	++m_nDiffGeneration;
	if (_sBefore.size() + _sAfter.size() < m_nAsyncBytes)
	{
		try { this->show_diff_(m_DiffFunction(_sBefore, _sAfter)); }
		catch (const std::exception& _Error) { ::OutputDebugStringA(_Error.what()); }
		return;
	}
	this->set_diff_(S_RENDER{ L"대용량 차이를 계산하는 중…", {} });
	try
	{
		if (!m_pWorker)
		{
			auto pWorker = std::make_shared<S_DIFF_WORKER>();
			pWorker->Diff = m_DiffFunction;
			pWorker->hNotify = m_hWnd;
			std::thread(&S_DIFF_WORKER::Run, pWorker).detach();
			m_pWorker = std::move(pWorker);
		}
		{
			const std::lock_guard Lock(m_pWorker->Mutex);
			m_pWorker->Next = S_DIFF_WORKER::S_JOB{ m_nDiffGeneration, _sBefore, _sAfter };
		}
		m_nPendingGeneration = m_nDiffGeneration;
		m_pWorker->Wake.notify_one();
	}
	catch (const std::exception& _Error)
	{
		this->set_diff_(S_RENDER{ L"차이 계산 실패: " + from_message(_Error.what()), {} });
	}
}

// 원본 _poll_diff. 20ms 타이머 대신 작업 스레드가 메시지를 보낸다.
void C_HISTORY_VIEW::complete_diffs_()
{
	if (!m_pWorker) { return; }
	std::vector<S_DIFF_WORKER::S_DONE> Done;
	{
		const std::lock_guard Lock(m_pWorker->Mutex);
		Done.swap(m_pWorker->Done);
	}
	for (const S_DIFF_WORKER::S_DONE& Result : Done)
	{
		if (m_nPendingGeneration != std::optional<std::uint64_t>(Result.nGeneration)) { continue; }
		m_nPendingGeneration.reset();
		if (Result.nGeneration != m_nDiffGeneration) { continue; }
		if (Result.bFailed)
		{
			this->set_diff_(S_RENDER{ L"차이 계산 실패: " + Result.sError, {} });
		}
		else { this->show_diff_(Result.Diff); }
	}
}

void C_HISTORY_VIEW::stop_worker_()
{
	if (!m_pWorker) { return; }
	{
		const std::lock_guard Lock(m_pWorker->Mutex);
		m_pWorker->bStop = true;
		m_pWorker->hNotify = nullptr;
		m_pWorker->Next.reset();
	}
	m_pWorker->Wake.notify_all();
	m_pWorker.reset();
	m_nPendingGeneration.reset();
}

void C_HISTORY_VIEW::render_(HWND _hRich, const S_RENDER& _Content, HWND _hHint)
{
	if (!_hRich) { return; }
	::SendMessageW(_hRich, WM_SETREDRAW, FALSE, 0);
	SETTEXTEX Set{ ST_DEFAULT, 1200 };
	// 앞 내용의 서식을 물려받지 않도록 먼저 비운다.
	::SendMessageW(_hRich, EM_SETTEXTEX, reinterpret_cast<WPARAM>(&Set), reinterpret_cast<LPARAM>(L""));
	// EM_SETTEXTEX 는 "{\rtf" 로 시작하는 본문을 RTF 로 읽는다 - 본문은 글자 그대로 넣는다.
	::SetWindowTextW(_hRich, _Content.sText.c_str());

	CHARFORMAT2W Format{};
	Format.cbSize = sizeof(Format);
	Format.dwMask = CFM_COLOR | CFM_BACKCOLOR;
	Format.dwEffects = CFE_AUTOBACKCOLOR;
	Format.crTextColor = m_Palette.nText;
	::SendMessageW(_hRich, EM_SETCHARFORMAT, SCF_ALL, reinterpret_cast<LPARAM>(&Format));

	PARAFORMAT2 Paragraph{};
	Paragraph.cbSize = sizeof(Paragraph);
	Paragraph.dwMask = PFM_TABSTOPS;
	Paragraph.cTabCount = MAX_TAB_STOPS;
	for (LONG i = 0; i < MAX_TAB_STOPS; ++i) { Paragraph.rgxTabs[i] = TAB_STOP_TWIPS * (i + 1); }
	CHARRANGE All{ 0, -1 };
	::SendMessageW(_hRich, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&All));
	::SendMessageW(_hRich, EM_SETPARAFORMAT, 0, reinterpret_cast<LPARAM>(&Paragraph));

	for (const S_SPAN& Span : _Content.Spans)
	{
		CHARRANGE Range{ Span.nStart, Span.nEnd };
		::SendMessageW(_hRich, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&Range));
		CHARFORMAT2W Color{};
		Color.cbSize = sizeof(Color);
		Color.dwMask = CFM_BACKCOLOR | (Span.bHasText ? CFM_COLOR : 0);
		Color.crBackColor = Span.nBack;
		Color.crTextColor = Span.nTextColor;
		::SendMessageW(_hRich, EM_SETCHARFORMAT, SCF_SELECTION, reinterpret_cast<LPARAM>(&Color));
	}
	CHARRANGE Top{ 0, 0 };
	::SendMessageW(_hRich, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&Top));
	::SendMessageW(_hRich, WM_VSCROLL, SB_TOP, 0);
	::SendMessageW(_hRich, WM_SETREDRAW, TRUE, 0);
	::InvalidateRect(_hRich, nullptr, TRUE);
	::ShowWindow(_hHint, _Content.sText.empty() ? SW_SHOWNA : SW_HIDE);
}

void C_HISTORY_VIEW::apply_fonts_()
{
	NONCLIENTMETRICSW Metrics{};
	Metrics.cbSize = sizeof(Metrics);
	if (!::SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(Metrics), &Metrics, 0, m_nDpi)) { return; }
	const HFONT hFont = ::CreateFontIndirectW(&Metrics.lfMessageFont);
	if (!hFont) { return; }
	for (const HWND hControl : { m_hNotice, m_hRole, m_hTab, m_hEvents, m_hRevisions, m_hSelection,
		m_hRestore, m_hPreviewHint, m_hDiffHint })
	{
		::SendMessageW(hControl, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
	}
	if (m_hFont) { ::DeleteObject(m_hFont); }
	m_hFont = hFont;
	// 행 너비는 글꼴을 따른다. 크기 변경(layout_)은 이 값만 쓴다.
	m_nEventsWidest = this->widest_row_(m_hEvents);
	m_nRevisionsWidest = this->widest_row_(m_hRevisions);

	const LONG nHeight = Metrics.lfMessageFont.lfHeight;
	// 원본의 본문 글꼴은 앱 글꼴(메시지 글꼴)이고, 차이 보기의 "monospace" 는 Windows 에 없는
	// 이름이라 Qt 가 Tahoma 로 그린다(실측).
	// CEILING: RichEdit 글자 크기는 point 기준이라 모니터 DPI 가 시스템 DPI 와 다르면 편집기와
	// 같은 크기 규칙을 따른다. 필요하면 두 곳에 EM_SETZOOM 을 함께 건다.
	for (const HWND hRich : { m_hPreview, m_hDiff })
	{
		CHARFORMAT2W Format{};
		Format.cbSize = sizeof(Format);
		Format.dwMask = CFM_FACE | CFM_SIZE | CFM_CHARSET;
		Format.bCharSet = DEFAULT_CHARSET;
		Format.yHeight = ::MulDiv(nHeight < 0 ? -nHeight : nHeight, 1440, static_cast<int>(m_nDpi));
		::wcscpy_s(Format.szFaceName,
			hRich == m_hDiff ? L"Tahoma" : Metrics.lfMessageFont.lfFaceName);
		::SendMessageW(hRich, EM_SETCHARFORMAT, SCF_DEFAULT, reinterpret_cast<LPARAM>(&Format));
	}
}

void C_HISTORY_VIEW::apply_colors_()
{
	if (m_bFollowSystemColors) { m_Palette = SystemHistoryPalette(); }
	if (!m_hWnd) { return; }
	if (m_hWindowBrush) { ::DeleteObject(m_hWindowBrush); }
	if (m_hBaseBrush) { ::DeleteObject(m_hBaseBrush); }
	m_hWindowBrush = ::CreateSolidBrush(m_Palette.nWindow);
	m_hBaseBrush = ::CreateSolidBrush(m_Palette.nBase);
	for (const HWND hList : { m_hEvents, m_hRevisions })
	{
		ListView_SetBkColor(hList, m_Palette.nBase);
		ListView_SetTextBkColor(hList, m_Palette.nBase);
		ListView_SetTextColor(hList, m_Palette.nText);
	}
	for (const HWND hRich : { m_hPreview, m_hDiff })
	{
		::SendMessageW(hRich, EM_SETBKGNDCOLOR, 0, static_cast<LPARAM>(m_Palette.nBase));
	}
	// 색·글꼴만 다시 입히는 것이라 읽던 자리와 선택은 그대로 둔다. 새 본문은 맨 위에서 시작한다.
	for (const auto& [hRich, pContent, hHint] : { std::tuple(m_hPreview, &m_Preview, m_hPreviewHint),
		std::tuple(m_hDiff, &m_Diff, m_hDiffHint) })
	{
		CHARRANGE Selection{};
		::SendMessageW(hRich, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&Selection));
		POINT Scroll{};
		::SendMessageW(hRich, EM_GETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&Scroll));
		this->render_(hRich, *pContent, hHint);
		::SendMessageW(hRich, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&Selection));
		::SendMessageW(hRich, EM_SETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&Scroll));
	}
	::RedrawWindow(m_hWnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

void C_HISTORY_VIEW::SetPalette(const S_HISTORY_PALETTE& _Palette)
{
	m_bFollowSystemColors = false;
	m_Palette = _Palette;
	this->apply_colors_();
}

void C_HISTORY_VIEW::OnThemeChanged()
{
	this->apply_colors_();
}

int C_HISTORY_VIEW::ActiveTab() const noexcept
{
	return(m_hTab ? TabCtrl_GetCurSel(m_hTab) : TAB_EVENTS);
}

void C_HISTORY_VIEW::SetActiveTab(int _nTab)
{
	if (!m_hTab) { return; }
	TabCtrl_SetCurSel(m_hTab, _nTab);
	this->show_tab_();
}

// 원본 QTabWidget: 포커스가 이전 쪽에 있었으면 새 쪽 목록으로 옮긴다.
void C_HISTORY_VIEW::show_tab_()
{
	const bool bEvents = this->ActiveTab() == TAB_EVENTS;
	const HWND hShow = bEvents ? m_hEvents : m_hRevisions;
	const HWND hHide = bEvents ? m_hRevisions : m_hEvents;
	const bool bMoveFocus = ::GetFocus() == hHide;
	::ShowWindow(hShow, SW_SHOWNA);
	if (bMoveFocus) { ::SetFocus(hShow); }
	::ShowWindow(hHide, SW_HIDE);
}

void C_HISTORY_VIEW::FocusFirst()
{
	if (m_hTab) { ::SetFocus(m_hTab); }
}

bool C_HISTORY_VIEW::PreTranslateMessage(MSG* _pMessage)
{
	if (!_pMessage || !m_hWnd || !::IsWindowVisible(m_hWnd)) { return(false); }
	if (_pMessage->hwnd != m_hWnd && !::IsChild(m_hWnd, _pMessage->hwnd)) { return(false); }
	const bool bKey = _pMessage->message == WM_KEYDOWN;
	const bool bSysKey = _pMessage->message == WM_SYSKEYDOWN;
	if (!bKey && !bSysKey) { return(false); }
	const bool bControl = ::GetKeyState(VK_CONTROL) < 0;
	const bool bShift = ::GetKeyState(VK_SHIFT) < 0;
	const bool bAlt = (_pMessage->lParam & (1 << 29)) != 0;
	if (m_BackRequest && ((bKey && _pMessage->wParam == VK_ESCAPE && !bControl && !bShift) ||
		(bSysKey && bAlt && _pMessage->wParam == VK_LEFT)))
	{
		const BackRequest Callback = m_BackRequest;
		Callback();
		return(true);
	}
	if (!bKey) { return(false); }
	const HWND hFocus = ::GetFocus();
	const bool bListFocus = hFocus == m_hEvents || hFocus == m_hRevisions;
	if (_pMessage->wParam == VK_TAB)
	{
		if (bControl)
		{
			if (!bListFocus && hFocus != m_hTab) { return(false); }
			this->SetActiveTab(this->ActiveTab() == TAB_EVENTS ? TAB_REVISIONS : TAB_EVENTS);
			return(true);
		}
		std::vector<HWND> Order{ m_hTab, this->ActiveTab() == TAB_EVENTS ? m_hEvents : m_hRevisions };
		if (::IsWindowEnabled(m_hRestore)) { Order.push_back(m_hRestore); }
		Order.push_back(m_hPreview);
		Order.push_back(m_hDiff);
		const auto it = std::find(Order.begin(), Order.end(), hFocus);
		const std::size_t nCount = Order.size();
		const std::size_t nIndex = it == Order.end() ? (bShift ? 0 : nCount - 1) :
			static_cast<std::size_t>(it - Order.begin());
		::SetFocus(Order[(nIndex + (bShift ? nCount - 1 : 1)) % nCount]);
		return(true);
	}
	if (bControl && !bShift && _pMessage->wParam == 'A' && hFocus == m_hRevisions)
	{
		ListView_SetItemState(m_hRevisions, -1, LVIS_SELECTED, LVIS_SELECTED);
		return(true);
	}
	if (bControl && !bShift && _pMessage->wParam == 'C' && bListFocus)
	{
		const int nItem = ListView_GetNextItem(hFocus, -1, LVNI_FOCUSED);
		if (nItem >= 0) { copy_to_clipboard(m_hWnd, item_text(hFocus, nItem)); }
		return(true);
	}
	return(false);
}

// 모든 행을 재므로 내용이나 글꼴이 바뀔 때만 부른다.
int C_HISTORY_VIEW::widest_row_(HWND _hList) const
{
	int nWidest = 0;
	const int nCount = ListView_GetItemCount(_hList);
	for (int i = 0; i < nCount; ++i)
	{
		const std::wstring sText = item_text(_hList, i);
		nWidest = (std::max)(nWidest, static_cast<int>(::SendMessageW(_hList, LVM_GETSTRINGWIDTHW, 0,
			reinterpret_cast<LPARAM>(sText.c_str()))));
	}
	return(nWidest);
}

void C_HISTORY_VIEW::update_columns_()
{
	for (const auto& [hList, nWidest] : { std::pair(m_hEvents, m_nEventsWidest),
		std::pair(m_hRevisions, m_nRevisionsWidest) })
	{
		RECT Client{};
		::GetClientRect(hList, &Client);
		ListView_SetColumnWidth(hList, 0,
			(std::max)(nWidest + ::MulDiv(16, static_cast<int>(m_nDpi), 96), static_cast<int>(Client.right)));
	}
}

// 원본 QVBoxLayout: 안내(보일 때), 설명, 탭(1), 선택 줄, 미리보기(1), 차이(2).
void C_HISTORY_VIEW::layout_()
{
	if (!m_hWnd || !m_hDiffHint) { return; }
	RECT Client{};
	::GetClientRect(m_hWnd, &Client);
	const auto px = [this](int _nDip) { return(::MulDiv(_nDip, static_cast<int>(m_nDpi), 96)); };
	const int nMargin = px(MARGIN_DIP);
	const int nSpacing = px(SPACING_DIP);
	const int nWidth = (std::max)(1, static_cast<int>(Client.right) - 2 * nMargin);
	const auto text_size = [this](HWND _hControl, int _nLimit, UINT _uFlags) {
		const std::wstring sText = window_text(_hControl);
		RECT Area{ 0, 0, _nLimit, 0 };
		const HDC hDc = ::GetDC(_hControl);
		const HGDIOBJ hOld = ::SelectObject(hDc, m_hFont ? m_hFont : ::GetStockObject(DEFAULT_GUI_FONT));
		::DrawTextW(hDc, sText.c_str(), static_cast<int>(sText.size()), &Area, _uFlags | DT_CALCRECT | DT_NOPREFIX);
		::SelectObject(hDc, hOld);
		::ReleaseDC(_hControl, hDc);
		return(SIZE{ Area.right, Area.bottom });
	};
	int y = nMargin;
	for (const HWND hLabel : { m_hNotice, m_hRole })
	{
		if (hLabel == m_hNotice && !m_bNoticeVisible) { continue; }
		const int nHeight = text_size(hLabel, nWidth, DT_WORDBREAK).cy;
		::MoveWindow(hLabel, nMargin, y, nWidth, nHeight, TRUE);
		y += nHeight + nSpacing;
	}
	const int nRow = px(ROW_DIP);
	const int nRest = (std::max)(0, static_cast<int>(Client.bottom) - y - nMargin - nRow - 3 * nSpacing);
	const int nPreview = nRest / 4;
	const int nDiff = nRest / 2;
	const int nTabs = nRest - nPreview - nDiff;

	::MoveWindow(m_hTab, nMargin, y, nWidth, nTabs, TRUE);
	RECT Page{ 0, 0, nWidth, nTabs };
	TabCtrl_AdjustRect(m_hTab, FALSE, &Page);
	for (const HWND hList : { m_hEvents, m_hRevisions })
	{
		::MoveWindow(hList, nMargin + Page.left, y + Page.top,
			(std::max)(0L, Page.right - Page.left), (std::max)(0L, Page.bottom - Page.top), TRUE);
	}
	y += nTabs + nSpacing;
	const int nButton = (std::max)(px(75),
		static_cast<int>(text_size(m_hRestore, 0, DT_SINGLELINE).cx) + px(24));
	::MoveWindow(m_hSelection, nMargin, y, (std::max)(1, nWidth - nButton - nSpacing), nRow, TRUE);
	::MoveWindow(m_hRestore, nMargin + nWidth - nButton, y, nButton, nRow, TRUE);
	y += nRow + nSpacing;
	::MoveWindow(m_hPreview, nMargin, y, nWidth, nPreview, TRUE);
	y += nPreview + nSpacing;
	::MoveWindow(m_hDiff, nMargin, y, nWidth, nDiff, TRUE);
	for (const auto& [hRich, hHint] : { std::pair(m_hPreview, m_hPreviewHint), std::pair(m_hDiff, m_hDiffHint) })
	{
		RECT Area{};
		::GetClientRect(hRich, &Area);
		::MapWindowPoints(hRich, m_hWnd, reinterpret_cast<POINT*>(&Area), 2);
		const int nInset = px(4);
		const int nHintWidth = (std::max)(0, static_cast<int>(Area.right - Area.left) - 2 * nInset);
		const int nHintHeight = (std::min)(static_cast<int>(text_size(hHint, nHintWidth, DT_WORDBREAK).cy),
			(std::max)(0, static_cast<int>(Area.bottom - Area.top) - nInset));
		::MoveWindow(hHint, Area.left + nInset, Area.top + nInset, nHintWidth, nHintHeight, TRUE);
	}
	this->update_columns_();
}

LRESULT C_HISTORY_VIEW::on_notify_(const NMHDR* _pHeader)
{
	if (_pHeader->hwndFrom == m_hTab && _pHeader->code == TCN_SELCHANGE)
	{
		this->show_tab_();
		return(0);
	}
	if (_pHeader->code != LVN_ITEMCHANGED || m_bSuppress) { return(0); }
	const auto* pChange = reinterpret_cast<const NMLISTVIEW*>(_pHeader);
	if (!(pChange->uChanged & LVIF_STATE)) { return(0); }
	if (_pHeader->hwndFrom == m_hEvents)
	{
		// 원본은 currentItemChanged 에만 반응한다 - 이미 현재인 행을 다시 눌러도 그대로다.
		if ((pChange->uNewState & LVIS_FOCUSED) && !(pChange->uOldState & LVIS_FOCUSED))
		{
			this->event_selected_(pChange->iItem);
		}
	}
	else if (_pHeader->hwndFrom == m_hRevisions &&
		((pChange->uOldState ^ pChange->uNewState) & (LVIS_SELECTED | LVIS_FOCUSED)) != 0)
	{
		// 범위 선택은 항목마다 통지하므로 한 번으로 모은다(원본 itemSelectionChanged 한 번).
		if (!m_bSelectionPending)
		{
			m_bSelectionPending = true;
			::PostMessageW(m_hWnd, WM_HISTORY_SELECTION, 0, 0);
		}
	}
	return(0);
}

LRESULT CALLBACK C_HISTORY_VIEW::ListSubclass(HWND _hWnd, UINT _uMessage, WPARAM _wParam, LPARAM _lParam,
	UINT_PTR _uId, DWORD_PTR)
{
	if (_uMessage == WM_NCDESTROY) { ::RemoveWindowSubclass(_hWnd, &C_HISTORY_VIEW::ListSubclass, _uId); }
	const LRESULT nResult = ::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam);
	// Qt 목록은 현재 항목 없이 키보드 포커스를 받으면 첫 행을 현재로 삼는다(선택은 안 함).
	// 마우스로 눌러 들어온 경우는 눌린 행이 현재가 된다.
	if (_uMessage == WM_SETFOCUS && ::GetKeyState(VK_LBUTTON) >= 0 &&
		ListView_GetItemCount(_hWnd) > 0 && ListView_GetNextItem(_hWnd, -1, LVNI_FOCUSED) < 0)
	{
		ListView_SetItemState(_hWnd, 0, LVIS_FOCUSED, LVIS_FOCUSED);
	}
	return(nResult);
}

LRESULT CALLBACK C_HISTORY_VIEW::WindowProcedure(HWND _hWnd, UINT _uMessage, WPARAM _wParam, LPARAM _lParam)
{
	auto* pView = reinterpret_cast<C_HISTORY_VIEW*>(::GetWindowLongPtrW(_hWnd, GWLP_USERDATA));
	if (_uMessage == WM_NCCREATE)
	{
		const auto* pCreate = reinterpret_cast<const CREATESTRUCTW*>(_lParam);
		pView = static_cast<C_HISTORY_VIEW*>(pCreate->lpCreateParams);
		pView->m_hWnd = _hWnd;
		::SetWindowLongPtrW(_hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pView));
	}
	return(pView ? pView->handle_message_(_uMessage, _wParam, _lParam) :
		::DefWindowProcW(_hWnd, _uMessage, _wParam, _lParam));
}

LRESULT C_HISTORY_VIEW::handle_message_(UINT _uMessage, WPARAM _wParam, LPARAM _lParam)
{
	const HWND hWindow = m_hWnd;
	switch (_uMessage)
	{
	case WM_SIZE:
		this->layout_();
		return(0);
	case WM_ERASEBKGND:
		if (m_hWindowBrush)
		{
			RECT Client{};
			::GetClientRect(hWindow, &Client);
			::FillRect(reinterpret_cast<HDC>(_wParam), &Client, m_hWindowBrush);
			return(1);
		}
		break;
	case WM_CTLCOLORSTATIC:
	{
		const HWND hControl = reinterpret_cast<HWND>(_lParam);
		const bool bHint = hControl == m_hPreviewHint || hControl == m_hDiffHint;
		const HDC hDc = reinterpret_cast<HDC>(_wParam);
		::SetTextColor(hDc, bHint ? m_Palette.nPlaceholder : m_Palette.nWindowText);
		::SetBkColor(hDc, bHint ? m_Palette.nBase : m_Palette.nWindow);
		return(reinterpret_cast<LRESULT>(bHint ? m_hBaseBrush : m_hWindowBrush));
	}
	case WM_NOTIFY:
		return(this->on_notify_(reinterpret_cast<const NMHDR*>(_lParam)));
	case WM_COMMAND:
		if (reinterpret_cast<HWND>(_lParam) == m_hRestore && HIWORD(_wParam) == BN_CLICKED)
		{
			this->ConfirmAndRestore();
			return(0);
		}
		break;
	case WM_SETFOCUS:
		this->FocusFirst();
		return(0);
	case WM_HISTORY_SELECTION:
		this->flush_selection_();
		return(0);
	case WM_HISTORY_DIFF:
		this->complete_diffs_();
		return(0);
	case WM_DPICHANGED_AFTERPARENT:
		m_nDpi = ::GetDpiForWindow(hWindow);
		this->apply_fonts_();
		this->apply_colors_();
		this->layout_();
		return(0);
	case WM_SYSCOLORCHANGE:
	case WM_THEMECHANGED:
		this->OnThemeChanged();
		break;
	case WM_NCDESTROY:
		this->stop_worker_();
		::SetWindowLongPtrW(hWindow, GWLP_USERDATA, 0);
		m_hWnd = m_hNotice = m_hRole = m_hTab = m_hEvents = m_hRevisions = nullptr;
		m_hSelection = m_hRestore = m_hPreview = m_hDiff = m_hPreviewHint = m_hDiffHint = nullptr;
		m_bSelectionPending = false;
		m_bNoticeVisible = false;
		break;
	default:
		break;
	}
	return(::DefWindowProcW(hWindow, _uMessage, _wParam, _lParam));
}
