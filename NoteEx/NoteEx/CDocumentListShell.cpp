#include "CDocumentListShell.h"

#include "CDocumentPage.h"
#include "Resource.h"
#include "pynote/platform/win32_device_settings.h"

namespace
{
	// D8 INI 스키마에 이미 있는 typed Bool 키다(win32_device_settings.cpp:755, 기본값 false).
	constexpr char MULTI_SELECTION_KEY[] = "cards/multi_selection_enabled";

	bool append(HMENU _hMenu, UINT _nFlags, UINT_PTR _nId, const wchar_t* _pszText)
	{
		return(::AppendMenuW(_hMenu, _nFlags, _nId, _pszText) != FALSE);
	}

	HMENU command_menu(HMENU _hMenu, UINT _nCommand)
	{
		const int nCount = ::GetMenuItemCount(_hMenu);
		for (int nIndex = 0; nIndex < nCount; ++nIndex)
		{
			MENUITEMINFOW Item{};
			Item.cbSize = sizeof(Item);
			Item.fMask = MIIM_ID | MIIM_SUBMENU;
			if (!::GetMenuItemInfoW(_hMenu, static_cast<UINT>(nIndex), TRUE, &Item)) { continue; }
			if (Item.wID == _nCommand) { return(_hMenu); }
			if (Item.hSubMenu)
			{
				if (HMENU hFound = command_menu(Item.hSubMenu, _nCommand)) { return(hFound); }
			}
		}
		return(nullptr);
	}
}

HMENU pynote::shell::CreateRuntimeMenu()
{
	const HMENU hRoot = ::CreateMenu();
	const HMENU hWindow = ::CreatePopupMenu();
	const HMENU hFile = ::CreatePopupMenu();
	const HMENU hEdit = ::CreatePopupMenu();
	const HMENU hView = ::CreatePopupMenu();
	const HMENU hHelp = ::CreatePopupMenu();
	if (!hRoot || !hWindow || !hFile || !hEdit || !hView || !hHelp) { goto failed; }
	if (!append(hWindow, MF_STRING, IDM_NEW_WINDOW, L"새 창\tCtrl+Shift+N") ||
		!append(hFile, MF_STRING, IDM_NEW_DOCUMENT, L"새 문서\tCtrl+N") ||
		!append(hFile, MF_STRING, IDM_DOCUMENT_LIST, L"문서 목록…\tCtrl+Shift+O") ||
		!append(hFile, MF_SEPARATOR, 0, nullptr) ||
		// 원본 파일 메뉴 차례(main_window.py _create_menus): 열기, 저장, 다른 이름으로 저장, 결속 끊기.
		!append(hFile, MF_STRING, IDM_OPEN_FILE, L"열기…\tCtrl+O") ||
		!append(hFile, MF_STRING, IDM_SAVE_CARD, L"저장\tCtrl+S") ||
		!append(hFile, MF_STRING, IDM_SAVE_CARD_AS, L"다른 이름으로 저장…\tCtrl+Shift+S") ||
		!append(hFile, MF_STRING, IDM_UNBIND_FILE, L"파일 연결 끊기") ||
		!append(hFile, MF_SEPARATOR, 0, nullptr) ||
		!append(hFile, MF_STRING, IDM_IMPORT_TEXT, L"파일 가져오기…\tCtrl+Shift+I") ||
		!append(hFile, MF_STRING, IDM_EXPORT_TEXT, L"TXT/Markdown 내보내기…\tCtrl+Shift+E") ||
		!append(hFile, MF_SEPARATOR, 0, nullptr) ||
		!append(hFile, MF_STRING, IDM_CREATE_BACKUP, L"DB 백업 만들기…\tCtrl+Alt+B") ||
		!append(hFile, MF_STRING, IDM_RESTORE_BACKUP, L"DB 백업을 파일로 복원…\tCtrl+Alt+R") ||
		!append(hFile, MF_SEPARATOR, 0, nullptr) ||
		!append(hFile, MF_STRING, IDM_EXIT, L"끝내기") ||
		!append(hEdit, MF_STRING, IDM_FIND, L"찾기\tCtrl+F") ||
		!append(hEdit, MF_STRING, IDM_REPLACE, L"바꾸기\tCtrl+H") ||
		!append(hEdit, MF_STRING, IDM_GLOBAL_SEARCH, L"문서와 카드 검색…\tCtrl+P") ||
		!append(hEdit, MF_SEPARATOR, 0, nullptr) ||
		!append(hEdit, MF_STRING, IDM_SETTINGS, L"설정…") ||
		!append(hView, MF_STRING, IDM_RESET_GEOMETRY, L"창 위치와 크기 초기화") ||
		!append(hView, MF_SEPARATOR, 0, nullptr) ||
		!append(hView, MF_STRING, IDM_CARD_LIST, L"카드 목록\tCtrl+Shift+P") ||
		!append(hView, MF_STRING, IDM_HISTORY, L"변경 이력\tCtrl+Shift+H") ||
		// 원본 보기 메뉴 차례(main_window.py:931~936): 카드 목록, 변경 이력, 다중 선택, 줄바꿈, 집중.
		// 다중 선택과 줄바꿈은 원본 액션에 단축키가 없다.
		!append(hView, MF_STRING | MF_UNCHECKED, IDM_MULTI_SELECTION, L"카드 다중 선택") ||
		!append(hView, MF_STRING | MF_CHECKED, IDM_EDITOR_WRAP, L"편집기 줄 바꿈 표시") ||
		!append(hView, MF_STRING | MF_UNCHECKED, IDM_FOCUS_MODE, L"집중 모드\tF11") ||
		!append(hHelp, MF_STRING, IDM_FIRST_RUN_GUIDE, L"처음 사용 안내") ||
		!append(hHelp, MF_STRING, IDM_DATA_LOCATION, L"데이터 위치 표시") ||
		!append(hHelp, MF_STRING, IDM_LICENSES, L"오픈소스 라이선스") ||
		!append(hHelp, MF_STRING, IDM_ABOUT, L"NoteEx 정보") ||
		!append(hRoot, MF_POPUP, reinterpret_cast<UINT_PTR>(hWindow), L"창") ||
		!append(hRoot, MF_POPUP, reinterpret_cast<UINT_PTR>(hFile), L"파일") ||
		!append(hRoot, MF_POPUP, reinterpret_cast<UINT_PTR>(hEdit), L"편집") ||
		!append(hRoot, MF_POPUP, reinterpret_cast<UINT_PTR>(hView), L"보기") ||
		!append(hRoot, MF_POPUP, reinterpret_cast<UINT_PTR>(hHelp), L"도움말")) { goto failed; }
	return(hRoot);
failed:
	if (hRoot) { ::DestroyMenu(hRoot); }
	else
	{
		if (hWindow) { ::DestroyMenu(hWindow); }
		if (hFile) { ::DestroyMenu(hFile); }
		if (hEdit) { ::DestroyMenu(hEdit); }
		if (hView) { ::DestroyMenu(hView); }
		if (hHelp) { ::DestroyMenu(hHelp); }
	}
	return(nullptr);
}

std::vector<ACCEL> pynote::shell::RuntimeAccelerators()
{
	return {
		{ FCONTROL | FSHIFT | FVIRTKEY, 'N', IDM_NEW_WINDOW },
		{ FCONTROL | FSHIFT | FVIRTKEY, 'O', IDM_DOCUMENT_LIST },
		{ FCONTROL | FVIRTKEY, 'P', IDM_GLOBAL_SEARCH },
		{ FCONTROL | FVIRTKEY, 'S', IDM_SAVE_CARD },
		{ FCONTROL | FVIRTKEY, 'F', IDM_FIND },
		{ FCONTROL | FVIRTKEY, 'H', IDM_REPLACE },
		{ FCONTROL | FSHIFT | FVIRTKEY, 'P', IDM_CARD_LIST },
		{ FCONTROL | FSHIFT | FVIRTKEY, 'H', IDM_HISTORY },
		{ FALT | FVIRTKEY, VK_LEFT, IDM_BACK },
		{ FVIRTKEY, VK_ESCAPE, IDM_BACK },
		{ FVIRTKEY, VK_F11, IDM_FOCUS_MODE },
		{ FCONTROL | FVIRTKEY, 'N', IDM_NEW_DOCUMENT },
		{ FCONTROL | FSHIFT | FVIRTKEY, 'I', IDM_IMPORT_TEXT },
		{ FCONTROL | FSHIFT | FVIRTKEY, 'E', IDM_EXPORT_TEXT },
		{ FCONTROL | FALT | FVIRTKEY, 'B', IDM_CREATE_BACKUP },
		{ FCONTROL | FALT | FVIRTKEY, 'R', IDM_RESTORE_BACKUP },
		{ FCONTROL | FVIRTKEY, 'O', IDM_OPEN_FILE },
		{ FCONTROL | FSHIFT | FVIRTKEY, 'S', IDM_SAVE_CARD_AS },
	};
}

namespace
{
	// 원본의 ApplicationShortcut 묶음이다. 닫기(Esc, Alt+Left)는 뺀다 - 문서 목록과 검색 창에서는
	// 그 창을 닫는 키다.
	bool is_application_shortcut(const MSG& _Message)
	{
		if (_Message.message != WM_KEYDOWN && _Message.message != WM_SYSKEYDOWN) { return(false); }
		const auto Down = [](int _nKey) { return((::GetKeyState(_nKey) & 0x8000) != 0); };
		const BYTE nModifiers = static_cast<BYTE>(FVIRTKEY | (Down(VK_CONTROL) ? FCONTROL : 0) |
			(Down(VK_SHIFT) ? FSHIFT : 0) | (Down(VK_MENU) ? FALT : 0));
		for (const ACCEL& Entry : pynote::shell::RuntimeAccelerators())
		{
			if (Entry.key != _Message.wParam || Entry.fVirt != nModifiers) { continue; }
			switch (Entry.cmd)
			{
			case IDM_NEW_WINDOW: case IDM_NEW_DOCUMENT: case IDM_DOCUMENT_LIST: case IDM_GLOBAL_SEARCH:
			case IDM_IMPORT_TEXT: case IDM_EXPORT_TEXT: case IDM_CREATE_BACKUP: case IDM_RESTORE_BACKUP:
			case IDM_CARD_LIST: case IDM_HISTORY: case IDM_FOCUS_MODE:
				return(true);
			default:
				return(false);
			}
		}
		return(false);
	}
}

bool pynote::shell::RouteFrameMessage(MSG* _pMessage, HWND _hFrame,
	const std::function<bool(MSG*)>& _PreTranslate, HACCEL _hAccelerator)
{
	if (!_pMessage || !::IsWindow(_hFrame)) { return(false); }
	if (_pMessage->hwnd != _hFrame && !::IsChild(_hFrame, _pMessage->hwnd))
	{
		// 문서 목록·검색 창에 포커스가 있을 때다. 모달 상자가 떠 있으면 프레임이 꺼져 있다.
		return(_hAccelerator && ::IsWindowEnabled(_hFrame) && is_application_shortcut(*_pMessage) &&
			::TranslateAcceleratorW(_hFrame, _hAccelerator, _pMessage) != FALSE);
	}
	if (_PreTranslate && _PreTranslate(_pMessage)) { return(true); }
	return(_hAccelerator && ::TranslateAcceleratorW(_hFrame, _hAccelerator, _pMessage) != FALSE);
}

bool pynote::shell::ApplyFocusMode(HWND _hMain, HMENU _hRuntimeMenu, HWND _hStatus,
	HWND _hDocumentList, bool _bEnabled)
{
	if (!::IsWindow(_hMain) || !_hRuntimeMenu || !::IsWindow(_hStatus)) { return(false); }
	if (!::SetMenu(_hMain, _bEnabled ? nullptr : _hRuntimeMenu)) { return(false); }
	::ShowWindow(_hStatus, _bEnabled ? SW_HIDE : SW_SHOW);
	if (_bEnabled && ::IsWindow(_hDocumentList)) { ::ShowWindow(_hDocumentList, SW_HIDE); }
	const HMENU hViewMenu = command_menu(_hRuntimeMenu, IDM_FOCUS_MODE);
	if (!hViewMenu) { return(false); }
	::CheckMenuItem(hViewMenu, IDM_FOCUS_MODE,
		MF_BYCOMMAND | (_bEnabled ? MF_CHECKED : MF_UNCHECKED));
	::DrawMenuBar(_hMain);
	return(true);
}

bool pynote::shell::ReadMultiSelectionSetting(
	const pynote::platform::C_WIN32_DEVICE_SETTINGS& _Settings)
{
	bool bEnabled = false;
	return(_Settings.GetBool(MULTI_SELECTION_KEY, &bEnabled) && bEnabled);
}

bool pynote::shell::ApplyMultiSelectionMenuState(HMENU _hRuntimeMenu, bool _bEnabled)
{
	const HMENU hViewMenu = command_menu(_hRuntimeMenu, IDM_MULTI_SELECTION);
	if (!hViewMenu) { return(false); }
	return(::CheckMenuItem(hViewMenu, IDM_MULTI_SELECTION,
		MF_BYCOMMAND | (_bEnabled ? MF_CHECKED : MF_UNCHECKED)) != static_cast<DWORD>(-1));
}

bool pynote::shell::SyncMultiSelection(
	const pynote::platform::C_WIN32_DEVICE_SETTINGS& _Settings, HMENU _hRuntimeMenu,
	::C_DOCUMENT_PAGE& _Page)
{
	const bool bEnabled = pynote::shell::ReadMultiSelectionSetting(_Settings);
	const bool bMenu = pynote::shell::ApplyMultiSelectionMenuState(_hRuntimeMenu, bEnabled);
	_Page.SetMultiSelectionEnabled(bEnabled);
	return(bMenu);
}

std::optional<bool> pynote::shell::ToggleMultiSelection(
	pynote::platform::C_WIN32_DEVICE_SETTINGS& _Settings, HMENU _hRuntimeMenu,
	::C_DOCUMENT_PAGE& _Page)
{
	const bool bEnabled = !pynote::shell::ReadMultiSelectionSetting(_Settings);
	_Settings.SetBool(MULTI_SELECTION_KEY, bEnabled);
	// 다른 창은 활성화될 때 이 값을 다시 읽으므로 지금 파일로 민다. 쓰기가 실패해도
	// 이 프로세스의 적용은 건너뛰지 않는다(원본 동등) - 실패는 Settings.LastError() 에 남는다.
	static_cast<void>(_Settings.Sync());
	if (!pynote::shell::SyncMultiSelection(_Settings, _hRuntimeMenu, _Page))
	{
		return(std::nullopt);
	}
	return(bEnabled);
}

pynote::shell::E_CARD_LIST_COMMAND pynote::shell::ResolveCardListCommand(
	bool _bHistoryVisible, bool _bHasSession)
{
	// mode_stack 은 편집 작업면과 이력 두 위젯뿐이라 "이력이 안 보임" = "편집 작업면이 보임" 이다.
	return(!_bHistoryVisible && _bHasSession ?
		E_CARD_LIST_COMMAND::RequestLeave : E_CARD_LIST_COMMAND::FocusCardList);
}
