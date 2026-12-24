#include "CImportDialog.h"

#include <commdlg.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <exception>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <thread>

namespace
{
	namespace app = pynote::core::application;

	constexpr wchar_t HOST_CLASS[] = L"NoteExImportWorkerHost";
	constexpr UINT WM_IMPORT_DELIVER = WM_APP + 1;
	constexpr int IDC_IMPORT_PATH = 4101;
	constexpr int IDC_IMPORT_BROWSE = 4102;

	// 대화 상자 단위(DLU) 크기. 컨트롤은 WM_INITDIALOG 에서 만든다 - 만든 순서가 탭 순서다
	// (원본: 경로 칸 -> 파일 선택 -> OK -> Cancel).
	std::vector<WORD> dialog_template()
	{
		std::vector<WORD> Words;
		const auto push_dword = [&Words](DWORD _dwValue)
		{
			Words.push_back(LOWORD(_dwValue));
			Words.push_back(HIWORD(_dwValue));
		};
		const auto push_text = [&Words](const wchar_t* _pszText)
		{
			for (const wchar_t* p = _pszText; *p; ++p) { Words.push_back(static_cast<WORD>(*p)); }
			Words.push_back(0);
		};
		push_dword(DS_SETFONT | DS_MODALFRAME | WS_POPUP | WS_CAPTION | WS_SYSMENU);
		push_dword(0);
		Words.push_back(0);		// 컨트롤 수
		Words.push_back(0);		// x
		Words.push_back(0);		// y
		Words.push_back(220);	// cx
		Words.push_back(65);	// cy
		Words.push_back(0);		// 메뉴
		Words.push_back(0);		// 클래스
		push_text(L"파일 가져오기");
		Words.push_back(9);
		push_text(L"MS Shell Dlg 2");
		return(Words);
	}

	std::string wide_to_utf8(const std::wstring& _sText)
	{
		if (_sText.empty()) { return(std::string()); }
		const int nCount = ::WideCharToMultiByte(CP_UTF8, 0, _sText.data(), static_cast<int>(_sText.size()),
			nullptr, 0, nullptr, nullptr);
		std::string sResult(static_cast<std::size_t>(nCount), '\0');
		::WideCharToMultiByte(CP_UTF8, 0, _sText.data(), static_cast<int>(_sText.size()),
			sResult.data(), nCount, nullptr, nullptr);
		return(sResult);
	}
}

std::optional<std::wstring> pynote::shell::PickImportFileWithSystemDialog(HWND _hOwner)
{
	std::wstring sBuffer(32768, L'\0');
	OPENFILENAMEW Name{};
	Name.lStructSize = sizeof(Name);
	Name.hwndOwner = _hOwner;
	Name.lpstrFilter = L"모든 파일 (*)\0*\0";
	Name.lpstrFile = sBuffer.data();
	Name.nMaxFile = static_cast<DWORD>(sBuffer.size());
	Name.lpstrTitle = L"파일 가져오기";
	Name.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
	if (!::GetOpenFileNameW(&Name)) { return(std::nullopt); }
	std::wstring sResult(sBuffer.c_str());
	std::replace(sResult.begin(), sResult.end(), L'\\', L'/');
	return(sResult);
}

void pynote::shell::ShowImportWarningBox(HWND _hOwner, const std::wstring& _sTitle,
	const std::wstring& _sMessage)
{
	::MessageBoxW(_hOwner, _sMessage.c_str(), _sTitle.c_str(), MB_OK | MB_ICONWARNING);
}

C_IMPORT_DIALOG::~C_IMPORT_DIALOG() { this->Cancel(); }

bool C_IMPORT_DIALOG::Open(HINSTANCE _hInstance, HWND _hOwner)
{
	if (m_hWnd || !m_Ports.PickFile || !m_Ports.ReportWarning) { return(false); }
	m_hInstance = _hInstance;
	m_hOwner = _hOwner ? ::GetAncestor(_hOwner, GA_ROOT) : nullptr;
	m_bAccepted = false;
	m_sSelected.clear();
	// 대화 상자가 포커스를 가져가기 전에 기억한다(닫을 때 되돌린다).
	m_hPreviousFocus = ::GetFocus();
	const std::vector<WORD> Template = dialog_template();
	if (!::CreateDialogIndirectParamW(_hInstance, reinterpret_cast<const DLGTEMPLATE*>(Template.data()),
		m_hOwner, &C_IMPORT_DIALOG::DialogProcedure, reinterpret_cast<LPARAM>(this)) || !m_hWnd)
	{
		if (m_hWnd) { ::DestroyWindow(m_hWnd); }
		return(false);
	}

	struct S_ENUM
	{
		HWND hDialog;
		HWND hOwner;
		std::vector<HWND>* pDisabled;
	} Enum{ m_hWnd, m_hOwner, &m_Disabled };
	::EnumThreadWindows(::GetCurrentThreadId(), [](HWND _hWnd, LPARAM _lParam) -> BOOL
	{
		auto* pEnum = reinterpret_cast<S_ENUM*>(_lParam);
		// 보이지 않는 창(IME 기본 창 등)은 건드리지 않는다. 소유자는 숨겨져 있어도 막는다.
		if (_hWnd != pEnum->hDialog && (_hWnd == pEnum->hOwner || ::IsWindowVisible(_hWnd)) &&
			::IsWindowEnabled(_hWnd))
		{
			::EnableWindow(_hWnd, FALSE);
			pEnum->pDisabled->push_back(_hWnd);
		}
		return(TRUE);
	}, reinterpret_cast<LPARAM>(&Enum));

	::ShowWindow(m_hWnd, SW_SHOWNORMAL);
	::SetFocus(m_hPath);
	return(true);
}

bool C_IMPORT_DIALOG::RunModal(HINSTANCE _hInstance, HWND _hOwner)
{
	if (!this->Open(_hInstance, _hOwner)) { return(false); }
	while (m_hWnd)
	{
		MSG Message{};
		const BOOL bResult = ::GetMessageW(&Message, nullptr, 0, 0);
		if (bResult == 0)
		{
			this->Cancel();
			::PostQuitMessage(static_cast<int>(Message.wParam));
			break;
		}
		if (bResult == -1) { this->Cancel(); break; }
		if (m_hWnd && ::IsDialogMessageW(m_hWnd, &Message)) { continue; }
		::TranslateMessage(&Message);
		::DispatchMessageW(&Message);
	}
	return(m_bAccepted);
}

void C_IMPORT_DIALOG::Cancel() noexcept { this->close_(false); }

void C_IMPORT_DIALOG::Block(HWND _hWnd)
{
	// 이미 꺼진 창은 다른 주인이 다시 켠다 - 여기서 목록에 넣지 않는다.
	if (!m_hWnd || !::IsWindow(_hWnd) || !::IsWindowEnabled(_hWnd)) { return; }
	::EnableWindow(_hWnd, FALSE);
	m_Disabled.push_back(_hWnd);
}

bool C_IMPORT_DIALOG::IsOpen() const noexcept { return(m_hWnd != nullptr); }

std::optional<std::wstring> C_IMPORT_DIALOG::SelectedPath() const
{
	const std::wstring sText = m_hWnd ? this->path_text_() : m_sSelected;
	if (sText.empty()) { return(std::nullopt); }
	return(sText);
}

std::wstring C_IMPORT_DIALOG::path_text_() const
{
	const int nLength = ::GetWindowTextLengthW(m_hPath);
	std::wstring sText(static_cast<std::size_t>(nLength) + 1, L'\0');
	const int nCopied = ::GetWindowTextW(m_hPath, sText.data(), nLength + 1);
	sText.resize(static_cast<std::size_t>(nCopied));
	return(sText);
}

void C_IMPORT_DIALOG::enable_others_() noexcept
{
	for (const HWND hWindow : m_Disabled)
	{
		if (::IsWindow(hWindow)) { ::EnableWindow(hWindow, TRUE); }
	}
	m_Disabled.clear();
}

void C_IMPORT_DIALOG::close_(bool _bAccepted) noexcept
{
	if (!m_hWnd) { return; }
	m_sSelected = this->path_text_();
	m_bAccepted = _bAccepted;
	// 다시 켠 뒤 파괴해야 활성화가 소유자에게 돌아간다.
	this->enable_others_();
	::DestroyWindow(m_hWnd);
	// 원본 QDialog 는 닫으면 exec 전의 위젯에 포커스를 돌려주지만, Win32 는 소유자 창까지만
	// 돌려준다. 그 사이 다른 곳(처리기·오류 상자)이 포커스를 옮겼으면 건드리지 않는다.
	const HWND hFocus = ::GetFocus();
	if (m_hOwner && (!hFocus || hFocus == m_hOwner) && ::IsChild(m_hOwner, m_hPreviousFocus))
	{
		::SetFocus(m_hPreviousFocus);
	}
}

INT_PTR CALLBACK C_IMPORT_DIALOG::DialogProcedure(HWND _hWnd, UINT _uMessage, WPARAM _wParam, LPARAM _lParam)
{
	auto* pDialog = reinterpret_cast<C_IMPORT_DIALOG*>(::GetWindowLongPtrW(_hWnd, DWLP_USER));
	if (_uMessage == WM_INITDIALOG)
	{
		pDialog = reinterpret_cast<C_IMPORT_DIALOG*>(_lParam);
		pDialog->m_hWnd = _hWnd;
		::SetWindowLongPtrW(_hWnd, DWLP_USER, _lParam);
	}
	return(pDialog ? pDialog->handle_message_(_uMessage, _wParam, _lParam) : FALSE);
}

bool C_IMPORT_DIALOG::create_controls_()
{
	const HFONT hFont = reinterpret_cast<HFONT>(::SendMessageW(m_hWnd, WM_GETFONT, 0, 0));
	const auto create = [&](DWORD _dwExStyle, const wchar_t* _pszClass, const wchar_t* _pszText,
		DWORD _dwStyle, int _nX, int _nY, int _nWidth, int _nHeight, int _nId) -> HWND
	{
		RECT Frame{ _nX, _nY, _nX + _nWidth, _nY + _nHeight };
		::MapDialogRect(m_hWnd, &Frame);
		const HWND hControl = ::CreateWindowExW(_dwExStyle, _pszClass, _pszText,
			WS_CHILD | WS_VISIBLE | _dwStyle, Frame.left, Frame.top, Frame.right - Frame.left,
			Frame.bottom - Frame.top, m_hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(_nId)),
			m_hInstance, nullptr);
		if (hControl && hFont) { ::SendMessageW(hControl, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), FALSE); }
		return(hControl);
	};
	const HWND hLabel = create(0, L"STATIC", L"가져올 파일을 선택해 주세요.", SS_NOPREFIX,
		7, 7, 206, 8, -1);
	m_hPath = create(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_READONLY,
		7, 19, 149, 14, IDC_IMPORT_PATH);
	m_hBrowse = create(0, L"BUTTON", L"파일 선택…", WS_TABSTOP | BS_PUSHBUTTON,
		159, 19, 54, 14, IDC_IMPORT_BROWSE);
	const HWND hOk = create(0, L"BUTTON", L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON,
		109, 43, 50, 14, IDOK);
	const HWND hCancel = create(0, L"BUTTON", L"Cancel", WS_TABSTOP | BS_PUSHBUTTON,
		163, 43, 50, 14, IDCANCEL);
	if (!hLabel || !m_hPath || !m_hBrowse || !hOk || !hCancel) { return(false); }
	// 원본 경로 칸은 길이 제한이 없다(EDIT 기본 30000 자 제한을 푼다).
	::SendMessageW(m_hPath, EM_SETLIMITTEXT, 0, 0);
	::SendMessageW(m_hWnd, DM_SETDEFID, IDOK, 0);
	return(true);
}

void C_IMPORT_DIALOG::choose_file_()
{
	const HWND hDialog = m_hWnd;
	const std::optional<std::wstring> Picked = m_Ports.PickFile(hDialog);
	// 선택 상자가 도는 동안 대화 상자가 사라졌을 수 있다.
	if (m_hWnd != hDialog || !::IsWindow(hDialog)) { return; }
	if (Picked && !Picked->empty()) { ::SetWindowTextW(m_hPath, Picked->c_str()); }
}

void C_IMPORT_DIALOG::accept_if_valid_()
{
	const std::wstring sPath = this->path_text_();
	std::error_code Error;
	if (sPath.empty() || !std::filesystem::is_regular_file(std::filesystem::path(sPath), Error))
	{
		m_Ports.ReportWarning(m_hWnd, L"가져오기", L"가져올 파일을 선택해 주세요.");
		return;
	}
	this->close_(true);
}

INT_PTR C_IMPORT_DIALOG::handle_message_(UINT _uMessage, WPARAM _wParam, LPARAM)
{
	switch (_uMessage)
	{
	case WM_INITDIALOG:
	{
		if (!this->create_controls_()) { ::DestroyWindow(m_hWnd); return(FALSE); }
		// 원본 QDialog 처럼 소유자 가운데에 띄우되, 소유자 화면의 작업 영역 밖으로는 내보내지 않는다.
		RECT Owner{};
		RECT Self{};
		if (m_hOwner && ::GetWindowRect(m_hOwner, &Owner) && ::GetWindowRect(m_hWnd, &Self))
		{
			const LONG nWidth = Self.right - Self.left;
			const LONG nHeight = Self.bottom - Self.top;
			LONG nX = Owner.left + ((Owner.right - Owner.left) - nWidth) / 2;
			LONG nY = Owner.top + ((Owner.bottom - Owner.top) - nHeight) / 2;
			MONITORINFO Monitor{};
			Monitor.cbSize = sizeof(Monitor);
			if (::GetMonitorInfoW(::MonitorFromWindow(m_hOwner, MONITOR_DEFAULTTONEAREST), &Monitor))
			{
				// 작업 영역이 대화 상자보다 작으면 왼쪽·위를 맞춘다(제목 표시줄이 보여야 한다).
				nX = (std::max)(Monitor.rcWork.left, (std::min)(nX, Monitor.rcWork.right - nWidth));
				nY = (std::max)(Monitor.rcWork.top, (std::min)(nY, Monitor.rcWork.bottom - nHeight));
			}
			::SetWindowPos(m_hWnd, nullptr, nX, nY, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
		}
		::SetFocus(m_hPath);
		return(FALSE);
	}
	case WM_COMMAND:
		if (HIWORD(_wParam) != BN_CLICKED) { return(FALSE); }
		if (LOWORD(_wParam) == IDOK) { this->accept_if_valid_(); return(TRUE); }
		if (LOWORD(_wParam) == IDCANCEL) { this->Cancel(); return(TRUE); }
		if (LOWORD(_wParam) == IDC_IMPORT_BROWSE) { this->choose_file_(); return(TRUE); }
		return(FALSE);
	case WM_CLOSE:
		this->Cancel();
		return(TRUE);
	case WM_NCDESTROY:
		// 바깥에서 파괴돼도(소유자 종료) 막아 둔 창을 되살리고 모달 루프를 깨운다.
		this->enable_others_();
		::SetWindowLongPtrW(m_hWnd, DWLP_USER, 0);
		m_hWnd = nullptr;
		m_hPath = nullptr;
		m_hBrowse = nullptr;
		::PostThreadMessageW(::GetCurrentThreadId(), WM_NULL, 0, 0);
		return(FALSE);
	default:
		return(FALSE);
	}
}

struct C_IMPORT_WORKER_HOST::S_SHARED : std::enable_shared_from_this<C_IMPORT_WORKER_HOST::S_SHARED>
{
	struct S_WORKER
	{
		std::thread Thread;
		std::shared_ptr<std::atomic<bool>> Done;
	};

	std::mutex Lock;
	std::deque<app::ImportTask> Queue;
	std::vector<S_WORKER> Workers;
	HWND hWnd{ nullptr };
	bool bClosed{ false };
};

C_IMPORT_WORKER_HOST::~C_IMPORT_WORKER_HOST() { this->Destroy(); }

bool C_IMPORT_WORKER_HOST::Initialize(HINSTANCE _hInstance)
{
	if (m_pShared) { return(true); }
	WNDCLASSEXW Class{};
	Class.cbSize = sizeof(Class);
	Class.hInstance = _hInstance;
	Class.lpfnWndProc = &C_IMPORT_WORKER_HOST::WindowProcedure;
	Class.lpszClassName = HOST_CLASS;
	if (!::RegisterClassExW(&Class) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) { return(false); }
	auto pShared = std::make_shared<S_SHARED>();
	pShared->hWnd = ::CreateWindowExW(0, HOST_CLASS, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
		_hInstance, pShared.get());
	if (!pShared->hWnd) { return(false); }
	m_pShared = std::move(pShared);
	return(true);
}

HWND C_IMPORT_WORKER_HOST::Hwnd() const noexcept { return(m_pShared ? m_pShared->hWnd : nullptr); }

void C_IMPORT_WORKER_HOST::Destroy() noexcept
{
	if (!m_pShared) { return; }
	const std::shared_ptr<S_SHARED> pShared = std::move(m_pShared);
	std::deque<app::ImportTask> Dropped;
	std::vector<S_SHARED::S_WORKER> Workers;
	HWND hWnd = nullptr;
	{
		const std::lock_guard<std::mutex> Guard(pShared->Lock);
		pShared->bClosed = true;
		Dropped.swap(pShared->Queue);
		Workers.swap(pShared->Workers);
		hWnd = pShared->hWnd;
		pShared->hWnd = nullptr;
	}
	if (hWnd && ::IsWindow(hWnd)) { ::DestroyWindow(hWnd); }
	for (auto& Worker : Workers)
	{
		if (Worker.Thread.joinable()) { Worker.Thread.join(); }
	}
}

app::ImportTaskRunner C_IMPORT_WORKER_HOST::TaskRunner() const
{
	return([Weak = std::weak_ptr<S_SHARED>(m_pShared)](app::ImportTask _Task)
	{
		const std::shared_ptr<S_SHARED> pShared = Weak.lock();
		if (!pShared) { return; }
		std::vector<std::thread> Finished;
		{
			const std::lock_guard<std::mutex> Guard(pShared->Lock);
			if (pShared->bClosed) { return; }
			auto& Workers = pShared->Workers;
			for (auto it = Workers.begin(); it != Workers.end();)
			{
				if (!it->Done->load()) { ++it; continue; }
				Finished.push_back(std::move(it->Thread));
				it = Workers.erase(it);
			}
			Workers.reserve(Workers.size() + 1);
		}
		for (auto& Thread : Finished) { Thread.join(); }
		auto pDone = std::make_shared<std::atomic<bool>>(false);
		std::thread Thread([Task = std::move(_Task), pDone]()
		{
			try { Task(); }
			catch (...) { ::OutputDebugStringW(L"가져오기 작업 스레드에서 예외가 빠져나왔습니다\n"); }
			pDone->store(true);
		});
		const std::lock_guard<std::mutex> Guard(pShared->Lock);
		pShared->Workers.push_back({ std::move(Thread), std::move(pDone) });
	});
}

app::ImportOwnerPoster C_IMPORT_WORKER_HOST::OwnerPoster() const
{
	return([Weak = std::weak_ptr<S_SHARED>(m_pShared)](app::ImportTask _Task)
	{
		const std::shared_ptr<S_SHARED> pShared = Weak.lock();
		if (!pShared) { return; }
		const std::lock_guard<std::mutex> Guard(pShared->Lock);
		if (pShared->bClosed) { return; }
		pShared->Queue.push_back(std::move(_Task));
		::PostMessageW(pShared->hWnd, WM_IMPORT_DELIVER, 0, 0);
	});
}

LRESULT CALLBACK C_IMPORT_WORKER_HOST::WindowProcedure(HWND _hWnd, UINT _uMessage, WPARAM _wParam, LPARAM _lParam)
{
	auto* pState = reinterpret_cast<S_SHARED*>(::GetWindowLongPtrW(_hWnd, GWLP_USERDATA));
	if (_uMessage == WM_NCCREATE)
	{
		const auto* pCreate = reinterpret_cast<const CREATESTRUCTW*>(_lParam);
		::SetWindowLongPtrW(_hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pCreate->lpCreateParams));
	}
	else if (_uMessage == WM_IMPORT_DELIVER && pState)
	{
		// 처리기가 모달 상자를 띄워 다시 들어올 수 있으므로 하나씩 꺼내 순서를 지킨다.
		const std::shared_ptr<S_SHARED> pKeep = pState->shared_from_this();
		for (;;)
		{
			app::ImportTask Task;
			{
				const std::lock_guard<std::mutex> Guard(pKeep->Lock);
				if (pKeep->bClosed || pKeep->Queue.empty()) { break; }
				Task = std::move(pKeep->Queue.front());
				pKeep->Queue.pop_front();
			}
			// 예외는 창 프로시저를 넘을 수 없다.
			try { Task(); }
			catch (const std::exception&) { ::OutputDebugStringW(L"가져오기 결과 처리에 실패했습니다\n"); }
		}
		return(0);
	}
	else if (_uMessage == WM_NCDESTROY && pState)
	{
		::SetWindowLongPtrW(_hWnd, GWLP_USERDATA, 0);
		const std::lock_guard<std::mutex> Guard(pState->Lock);
		pState->bClosed = true;
		pState->hWnd = nullptr;
	}
	return(::DefWindowProcW(_hWnd, _uMessage, _wParam, _lParam));
}

bool pynote::shell::RunImportDialog(HINSTANCE _hInstance, HWND _hOwner,
	app::C_IMPORT_CONTROLLER* _pController, const std::string& _sRequestWindowId,
	const std::function<std::optional<std::string>()>& _ActiveDocumentId, S_IMPORT_DIALOG_PORTS _Ports,
	const std::function<void(C_IMPORT_DIALOG*)>& _Running)
{
	if (!_pController) { return(false); }
	C_IMPORT_DIALOG Dialog(std::move(_Ports));
	if (_Running) { _Running(&Dialog); }
	const bool bAccepted = Dialog.RunModal(_hInstance, _hOwner);
	if (_Running) { _Running(nullptr); }
	if (!bAccepted) { return(false); }
	const std::optional<std::wstring> Path = Dialog.SelectedPath();
	if (!Path) { return(false); }
	_pController->StartImport(_sRequestWindowId,
		_ActiveDocumentId ? _ActiveDocumentId() : std::nullopt, wide_to_utf8(*Path));
	return(true);
}
