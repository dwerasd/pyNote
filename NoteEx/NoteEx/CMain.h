#pragma once

#include <atlbase.h>
#include <atlapp.h>
#include <atlwin.h>
#include <atlframe.h>
#include <atlcrack.h>
#include <atlgdi.h>
#include <atluser.h>
#include <atldlgs.h>

#include <D2DWrapp/D2DDevice.h>
#include <D2DWrapp/D2DSwapTarget.h>
#include <D2DWrapp/D2DBrushCache.h>
#include <D2DWrapp/D2DText.h>
#pragma comment(lib, "D2DWrapp")

#include "Resource.h"
#include "CChangeBus.h"
#include "CDocumentListDialog.h"
#include "CDocumentListShell.h"
#include "CDocumentPage.h"
#include "CWindowLayout.h"
#include "pynote/core/application/window_lifecycle.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

class CApplication;
class C_MAIN;

class C_MAIN_PANE_HOST final : public CWindowImpl<C_MAIN_PANE_HOST>
{
public:
	DECLARE_WND_CLASS_EX(L"NoteExPaneHost", CS_HREDRAW | CS_VREDRAW, COLOR_WINDOW)

	void Initialize(C_MAIN* _pOwner, bool _bEditor) noexcept
	{
		m_pOwner = _pOwner;
		m_bEditor = _bEditor;
	}

	BEGIN_MSG_MAP(C_MAIN_PANE_HOST)
		MESSAGE_HANDLER(WM_ERASEBKGND, OnEraseBkgnd)
		MESSAGE_HANDLER(WM_PAINT, OnPaint)
	END_MSG_MAP()

	LRESULT OnEraseBkgnd(UINT, WPARAM, LPARAM, BOOL&) { return(1); }
	LRESULT OnPaint(UINT, WPARAM, LPARAM, BOOL&);

private:
	C_MAIN* m_pOwner{ nullptr };
	bool m_bEditor{ false };
};

// 한 인스턴스는 한 HWND와 한 document/workspace identity만 소유한다. 프로세스 자원과
// 생명주기 판정은 CApplication이 소유하고 native callback은 stable token만 전달한다.
class C_MAIN : public CFrameWindowImpl<C_MAIN>
{
private:
	HINSTANCE m_hInst{ nullptr };
	CApplication* m_pApplication{ nullptr };
	pynote::core::application::WINDOW_TOKEN m_Token{ 0 };
	std::string m_sWorkspaceId;
	std::optional<std::string> m_sDocumentId{};
	std::wstring m_sTitle;
	d2d::C_D2D_SWAP_TARGET m_mainTarget;
	pynote::shell::C_WINDOW_SPLITTER m_Splitter;
	C_MAIN_PANE_HOST m_LeftPane;
	C_MAIN_PANE_HOST m_EditorPane;
	C_DOCUMENT_PAGE m_DocumentPage;
	// 원본 _document_list_dialog 처럼 처음 열 때 만든다.
	C_DOCUMENT_LIST_DIALOG m_DocumentList;
	HWND m_hStatus{ nullptr };
	// 비활성화 직전에 포커스를 가졌던 자식.
	HWND m_hLastFocus{ nullptr };
	HMENU m_hRuntimeMenu{ nullptr };
	pynote::shell::SUBSCRIPTION_TOKEN m_ChangeSubscription{ 0 };
	// 원본 _publishing_page_content_change(main_window.py:1110~1114) 의 재진입 가드다.
	// 발행을 시작한 창은 자기 페이지를 다시 채우지 않는다 - 제목·상태 바는 무관하게 돈다.
	bool m_bPublishingPageContentChange{ false };
	bool m_bFocusMode{ false };
	bool m_bD2DReady{ false };
	bool m_bCleaned{ false };
	// 상태 바에 편집기 상태 대신 싣는 초안 통지다(원본 _set_status 의 "초안 보호됨"·"저장 실패"). 그
	// 초안의 세션을 쥐고 있을 때만 쓴다.
	struct S_DRAFT_NOTICE
	{
		std::string sDraftId;
		std::wstring sText;
		bool bFailed{ false };
	};
	std::optional<S_DRAFT_NOTICE> m_DraftNotice{};
	// 마지막으로 상태 바에 쓴 저장 상태 문안이다.
	std::wstring m_sShownSaveState;

	// 첫 실행 안내 띠(원본 first_run_banner). 원본처럼 창을 닫을 때까지 남는다.
	HWND m_hNotice{ nullptr };
	CFont m_NoticeFont;
	void show_first_run_(bool _bForce);
	// 띠를 _Client 위쪽에 놓고 차지한 높이를 돌려준다. 띠가 없으면 0 이다.
	int layout_notice_(const RECT& _Client);
	void export_cards_(const std::vector<std::string>& _CardIds);

	std::wstring save_state_text_() const;
	void refresh_save_state_();
	// 편집면 아래 상태 표시가 같은 초안 통지를 보게 넘긴다.
	void forward_draft_notice_();
	void protect_on_deactivate_();
	void abandon_document_();
	bool save_geometry();
	bool restore_geometry(bool _bAllowLegacyFallback, bool* _pbMaximized);
	void layout_children();
	void render_();
	void subscribe_change_bus_();
	void unsubscribe_change_bus_();
	void on_document_changed_(const std::string& _sDocumentId);
	void on_page_content_changed_();
	void update_title_();
	void update_status_();
	bool open_page_();
	// 원본 _apply_settings + DocumentPage.apply_settings 다. 설정을 저장한 이 창에만 반영한다.
	void apply_device_settings_();
	bool show_document_(const std::string& _sDocumentId);
	bool refill_after_document_removal_();
	friend class C_MAIN_PANE_HOST;

public:
	DECLARE_FRAME_WND_CLASS(L"NoteExMainWindow", IDC_NOTEEX)

	C_MAIN() = default;
	~C_MAIN() = default;

	bool Init(
		HINSTANCE _hInstance, CApplication* _pApplication,
		pynote::core::application::WINDOW_TOKEN _Token,
		std::string _sWorkspaceId, std::optional<std::string> _sDocumentId,
		std::wstring _sTitle, bool _bAllowLegacyGeometryFallback);
	bool Protect();
	pynote::core::application::E_LEAVE_RESULT RequestLeave();
	bool PersistState();
	// 세션 종료의 저장이다 - 작업 공간 행과 창 geometry 만 쓴다(원본 persist_window_state).
	bool PersistSessionState();
	// 초안 서비스의 통지다. 편집(유휴 타이머 재설정)·보호 완료·쓰기 실패.
	void OnDraftEdited();
	void ShowDraftProtected(const std::string& _sDraftId, std::int64_t _nUpdatedAtUs);
	void ShowDraftWriteFailed(const std::string& _sDraftId, const std::wstring& _sMessage);
	bool Cleanup();
	void DestroyNative();
	// 원본 cleanup_empty_card_before_exit(main_window.py:330) - 실패·예외는 닫기를 막지 않는다.
	void CleanupEmptyCardBeforeExit();
	bool PreTranslateMessage(MSG* _pMessage);
	static std::vector<ACCEL> RuntimeAccelerators();

	// 원본 open_document_local(main_window.py:388~431)의 사용자 주도 갈래다. 다른 창이 연
	// 문서인지는 CApplication::OpenDocument 가 먼저 확인한다.
	bool OpenDocumentLocal(const std::string& _sDocumentId);
	// 원본 DocumentPage.open_card(document_page.py:303~310).
	bool OpenCard(const std::string& _sCardId);
	// 원본 open_file_path(main_window.py) - 결속된 경로는 소유 문서의 카드를 열고, 아니면 이 문서에 연다.
	bool OpenFilePath(const std::wstring& _sPath);
	// 원본 can_leave_editor(protect_now=True) - 초안을 보호한 뒤 이탈 승인을 받는다.
	bool ApproveDocumentLeave();

	pynote::core::application::WINDOW_TOKEN Token() const noexcept { return(m_Token); }
	const std::string& WorkspaceId() const noexcept { return(m_sWorkspaceId); }

	C_DOCUMENT_PAGE& DocumentPage() noexcept { return(m_DocumentPage); }
	const C_DOCUMENT_PAGE& DocumentPage() const noexcept { return(m_DocumentPage); }
	HWND StatusHwnd() const noexcept { return(m_hStatus); }
	HWND NoticeHwnd() const noexcept { return(m_hNotice); }
	// 소유 문서는 제자리 전환과 외부 소멸 뒤 재채움으로 바뀐다.
	const std::optional<std::string>& DocumentId() const noexcept { return(m_sDocumentId); }
	HMENU RuntimeMenu() const noexcept { return(m_hRuntimeMenu); }
	bool FocusMode() const noexcept { return(m_bFocusMode); }
	C_DOCUMENT_LIST_DIALOG& DocumentList() noexcept { return(m_DocumentList); }

	BEGIN_MSG_MAP(C_MAIN)
		MESSAGE_HANDLER(WM_CREATE, OnCreate)
		MESSAGE_HANDLER(WM_CLOSE, OnClose)
		MESSAGE_HANDLER(WM_DESTROY, OnDestroy)
		MESSAGE_HANDLER(WM_NCDESTROY, OnNcDestroy)
		MESSAGE_HANDLER(WM_ACTIVATE, OnActivate)
		MESSAGE_HANDLER(WM_ENDSESSION, OnEndSession)
		MESSAGE_HANDLER(WM_SETFOCUS, OnSetFocus)
		MESSAGE_HANDLER(WM_ERASEBKGND, OnEraseBkgnd)
		MESSAGE_HANDLER(WM_SIZE, OnSize)
		MESSAGE_HANDLER(WM_DPICHANGED, OnDpiChanged)
		MESSAGE_HANDLER(WM_PAINT, OnPaint)
		MESSAGE_HANDLER(WM_SYSCOLORCHANGE, OnThemeChange)
		MESSAGE_HANDLER(WM_THEMECHANGED, OnThemeChange)
		COMMAND_ID_HANDLER(IDM_RESET_GEOMETRY, OnResetGeometry)
		COMMAND_ID_HANDLER(IDM_NEW_WINDOW, OnNewWindow)
		COMMAND_ID_HANDLER(IDM_NEW_DOCUMENT, OnNewDocument)
		COMMAND_ID_HANDLER(IDM_DOCUMENT_LIST, OnDocumentList)
		COMMAND_ID_HANDLER(IDM_GLOBAL_SEARCH, OnGlobalSearch)
		COMMAND_ID_HANDLER(IDM_IMPORT_TEXT, OnImportText)
		COMMAND_ID_HANDLER(IDM_SAVE_CARD, OnSaveCard)
		COMMAND_ID_HANDLER(IDM_OPEN_FILE, OnOpenFile)
		COMMAND_ID_HANDLER(IDM_SAVE_CARD_AS, OnSaveCardAs)
		COMMAND_ID_HANDLER(IDM_UNBIND_FILE, OnUnbindFile)
		COMMAND_ID_HANDLER(IDM_FIND, OnFind)
		COMMAND_ID_HANDLER(IDM_REPLACE, OnReplace)
		COMMAND_ID_HANDLER(IDM_CARD_LIST, OnCardList)
		COMMAND_ID_HANDLER(IDM_HISTORY, OnHistory)
		COMMAND_ID_HANDLER(IDM_BACK, OnBack)
		COMMAND_ID_HANDLER(IDM_MULTI_SELECTION, OnMultiSelection)
		COMMAND_ID_HANDLER(IDM_FOCUS_MODE, OnFocusMode)
		COMMAND_ID_HANDLER(IDM_SETTINGS, OnSettings)
		COMMAND_ID_HANDLER(IDM_EDITOR_WRAP, OnWrap)
		COMMAND_ID_HANDLER(IDM_EXIT, OnMenuExit)
		COMMAND_ID_HANDLER(IDM_ABOUT, OnMenuAbout)
		COMMAND_ID_HANDLER(IDM_EXPORT_TEXT, OnExportText)
		COMMAND_ID_HANDLER(IDM_CREATE_BACKUP, OnCreateBackup)
		COMMAND_ID_HANDLER(IDM_RESTORE_BACKUP, OnRestoreBackup)
		COMMAND_ID_HANDLER(IDM_FIRST_RUN_GUIDE, OnFirstRunGuide)
		COMMAND_ID_HANDLER(IDM_DATA_LOCATION, OnDataLocation)
		COMMAND_ID_HANDLER(IDM_LICENSES, OnLicenses)
		MESSAGE_HANDLER(WM_CTLCOLORSTATIC, OnNoticeColor)
		CHAIN_MSG_MAP(CFrameWindowImpl<C_MAIN>)
	END_MSG_MAP()

	LRESULT OnCreate(UINT, WPARAM, LPARAM, BOOL& _bHandled);
	LRESULT OnClose(UINT, WPARAM, LPARAM, BOOL& _bHandled);
	LRESULT OnDestroy(UINT, WPARAM, LPARAM, BOOL& _bHandled);
	LRESULT OnNcDestroy(UINT, WPARAM, LPARAM, BOOL& _bHandled);
	LRESULT OnActivate(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled);
	LRESULT OnEndSession(UINT, WPARAM _wParam, LPARAM, BOOL&);
	LRESULT OnSetFocus(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnEraseBkgnd(UINT, WPARAM, LPARAM, BOOL&) { return(1); }
	LRESULT OnSize(UINT, WPARAM, LPARAM, BOOL& _bHandled);
	LRESULT OnDpiChanged(UINT, WPARAM _wParam, LPARAM _lParam, BOOL& _bHandled);
	LRESULT OnPaint(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnThemeChange(UINT _uMessage, WPARAM, LPARAM, BOOL& _bHandled);
	LRESULT OnResetGeometry(WORD, WORD, HWND, BOOL&);
	LRESULT OnNewWindow(WORD, WORD, HWND, BOOL&);
	LRESULT OnNewDocument(WORD, WORD, HWND, BOOL&);
	LRESULT OnDocumentList(WORD, WORD, HWND, BOOL&);
	LRESULT OnGlobalSearch(WORD, WORD, HWND, BOOL&);
	LRESULT OnImportText(WORD, WORD, HWND, BOOL&);
	LRESULT OnSaveCard(WORD, WORD, HWND, BOOL&);
	LRESULT OnOpenFile(WORD, WORD, HWND, BOOL&);
	LRESULT OnSaveCardAs(WORD, WORD, HWND, BOOL&);
	LRESULT OnUnbindFile(WORD, WORD, HWND, BOOL&);
	LRESULT OnFind(WORD, WORD, HWND, BOOL&);
	LRESULT OnReplace(WORD, WORD, HWND, BOOL&);
	LRESULT OnCardList(WORD, WORD, HWND, BOOL&);
	LRESULT OnHistory(WORD, WORD, HWND, BOOL&);
	LRESULT OnBack(WORD, WORD, HWND, BOOL&);
	LRESULT OnMultiSelection(WORD, WORD, HWND, BOOL&);
	LRESULT OnFocusMode(WORD, WORD, HWND, BOOL&);
	LRESULT OnSettings(WORD, WORD, HWND, BOOL&);
	LRESULT OnWrap(WORD, WORD, HWND, BOOL&);
	LRESULT OnMenuExit(WORD, WORD, HWND, BOOL&);
	LRESULT OnMenuAbout(WORD, WORD, HWND, BOOL&);
	// 아래 여섯과 띠 색은 CMainFileMenu.cpp 에 있다.
	LRESULT OnExportText(WORD, WORD, HWND, BOOL&);
	LRESULT OnCreateBackup(WORD, WORD, HWND, BOOL&);
	LRESULT OnRestoreBackup(WORD, WORD, HWND, BOOL&);
	LRESULT OnFirstRunGuide(WORD, WORD, HWND, BOOL&);
	LRESULT OnDataLocation(WORD, WORD, HWND, BOOL&);
	LRESULT OnLicenses(WORD, WORD, HWND, BOOL&);
	LRESULT OnNoticeColor(UINT, WPARAM _wParam, LPARAM _lParam, BOOL& _bHandled);
};
