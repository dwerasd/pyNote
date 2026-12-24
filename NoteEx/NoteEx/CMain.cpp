#include "framework.h"
#include "CMain.h"

#include "CApplication.h"
#include "CCardList.h"
#include "CSettingsDialog.h"
#include "CTextEditor.h"
#include "pynote/core/application/draft_coordinator.h"
#include "pynote/platform/win32_device_settings.h"
#include "pynote/platform/win32_file_binding_support.h"

#include <algorithm>
#include <CommCtrl.h>
#include <ctime>
#include <cwchar>
#include <limits>
#include <utility>

namespace
{
	constexpr UINT LEFT_PANE_ID = 2001;
	constexpr UINT EDITOR_PANE_ID = 2002;

	std::wstring wide(const std::string& _sValue)
	{
		if (_sValue.empty()) { return(std::wstring{}); }
		const int nSize = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
			_sValue.data(), static_cast<int>(_sValue.size()), nullptr, 0);
		if (nSize <= 0) { return(std::wstring{}); }
		std::wstring Result(static_cast<std::size_t>(nSize), L'\0');
		if (::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, _sValue.data(),
			static_cast<int>(_sValue.size()), Result.data(), nSize) != nSize)
		{
			return(std::wstring{});
		}
		return(Result);
	}

	// 카드 목록 렌더 서비스·표시 설정 배선. 디바이스·브러시 캐시·텍스트 엔진은 CApplication
	// 소유이고 창이 서기 전에 이미 초기화돼 있다(CApplication.cpp:681~688).
	void bind_card_list(C_DOCUMENT_PAGE& _Page, CApplication& _Application)
	{
		_Page.SetRenderServices(&_Application.D2DDevice(), &_Application.BrushCache(),
			&_Application.TextEngine());
		S_CARD_LIST_DISPLAY Display;
		std::wstring sValue;
		if (_Application.Settings().GetString("display/time_format", &sValue) && !sValue.empty())
		{
			Display.sTimeFormat = sValue;
		}
		if (_Application.Settings().GetString("display/timezone", &sValue) && !sValue.empty())
		{
			Display.sTimeZone = sValue;
		}
		_Page.SetDisplaySettings(Display);
		// 카드 컨텍스트 메뉴와 드래그의 진짜 실행기는 앱이 건다 - 컨트롤 기본값은 비어 있어야
		// 시험 프로세스가 모달 팝업이나 모달 드래그 루프에 들지 않는다(W4 S4 spec §3.4.6).
		const S_APPLICATION_SERVICES& Services = _Application.Services();
		_Page.SetContextMenuExecutor(Services.TrackContextMenu);
		_Page.SetDragRunner(Services.RunDrag);
		_Page.SetDragDeletePrompt(Services.AskDragDelete);
	}
}

std::vector<ACCEL> C_MAIN::RuntimeAccelerators()
{
	return(pynote::shell::RuntimeAccelerators());
}

LRESULT C_MAIN_PANE_HOST::OnPaint(UINT, WPARAM, LPARAM, BOOL&)
{
	if (m_bEditor && m_pOwner)
	{
		m_pOwner->render_();
		::ValidateRect(this->m_hWnd, nullptr);
		return(0);
	}
	CPaintDC Dc(this->m_hWnd);
	RECT Frame{};
	this->GetClientRect(&Frame);
	Dc.FillSolidRect(&Frame, RGB(238, 241, 245));
	return(0);
}

bool C_MAIN::save_geometry()
{
	if (this->IsIconic() || !m_pApplication) { return(true); }
	pynote::shell::S_WINDOW_GEOMETRY Geometry;
	if (!pynote::shell::CaptureWindowGeometry(this->m_hWnd, &Geometry)) { return(false); }
	const std::vector<std::uint8_t> Bytes = pynote::shell::EncodeWindowGeometry(Geometry);
	const std::string sKey = pynote::shell::WindowGeometryKey(m_sWorkspaceId);
	if (Bytes.empty() || sKey.empty()) { return(false); }
	auto& Settings = m_pApplication->Settings();
	return(Settings.SetBytes(sKey, Bytes) && Settings.Sync());
}

bool C_MAIN::restore_geometry(bool _bAllowLegacyFallback, bool* _pbMaximized)
{
	if (!_pbMaximized || !m_pApplication) { return(false); }
	*_pbMaximized = false;
	const DWORD nStyle = static_cast<DWORD>(::GetWindowLongPtrW(this->m_hWnd, GWL_STYLE));
	const DWORD nExStyle = static_cast<DWORD>(::GetWindowLongPtrW(this->m_hWnd, GWL_EXSTYLE));
	const bool bHasMenu = ::GetMenu(this->m_hWnd) != nullptr;
	const auto WorkAreas = pynote::shell::EnumerateMonitorWorkAreas();
	RECT Frame{};
	bool bAdmitted = false;

	auto& Settings = m_pApplication->Settings();
	std::vector<std::uint8_t> Bytes;
	pynote::shell::S_WINDOW_GEOMETRY Geometry;
	const std::string sKey = pynote::shell::WindowGeometryKey(m_sWorkspaceId);
	if (!sKey.empty() && Settings.GetBytes(sKey, &Bytes) &&
		pynote::shell::DecodeWindowGeometry(Bytes, &Geometry))
	{
		const POINT SavedOrigin{ Geometry.nFrameXpx, Geometry.nFrameYpx };
		const UINT nRestoreDpi = pynote::shell::GetMonitorDpiForPoint(SavedOrigin, Geometry.nDpi);
		Frame = pynote::shell::MakeFrameRectForClientDips(
			{ Geometry.nFrameXpx, Geometry.nFrameYpx },
			{ Geometry.nClientWidthDip, Geometry.nClientHeightDip },
			nRestoreDpi, nStyle, nExStyle, bHasMenu);
		bAdmitted = pynote::shell::IntersectsMonitorWorkArea(Frame, WorkAreas);
		if (bAdmitted) { *_pbMaximized = Geometry.bMaximized; }
	}

	if (_bAllowLegacyFallback && !bAdmitted &&
		Settings.Contains("location/x") && Settings.Contains("location/y") &&
		Settings.Contains("location/w") && Settings.Contains("location/h"))
	{
		const int nUnset = (std::numeric_limits<int>::min)();
		const int nX = Settings.GetInt("location/x", nUnset);
		const int nY = Settings.GetInt("location/y", nUnset);
		const int nWidth = Settings.GetInt("location/w", nUnset);
		const int nHeight = Settings.GetInt("location/h", nUnset);
		if (nX != nUnset && nY != nUnset && nWidth > 0 && nHeight > 0)
		{
			Frame = { nX, nY, nX + nWidth, nY + nHeight };
			bAdmitted = pynote::shell::IntersectsMonitorWorkArea(Frame, WorkAreas);
		}
	}

	if (!bAdmitted)
	{
		RECT WorkArea{};
		UINT nDpi = USER_DEFAULT_SCREEN_DPI;
		if (!pynote::shell::GetMonitorWorkAreaForWindow(this->m_hWnd, &WorkArea, &nDpi)) { return(false); }
		Frame = pynote::shell::MakeCenteredDefaultFrame(WorkArea, nDpi, nStyle, nExStyle, bHasMenu);
		*_pbMaximized = false;
	}

	return(::SetWindowPos(this->m_hWnd, nullptr, Frame.left, Frame.top,
		Frame.right - Frame.left, Frame.bottom - Frame.top,
		SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOZORDER) != FALSE);
}

void C_MAIN::layout_children()
{
	if (!m_Splitter.IsWindow()) { return; }
	RECT Client{};
	this->GetClientRect(&Client);
	if (m_hStatus && ::IsWindowVisible(m_hStatus))
	{
		::SendMessageW(m_hStatus, WM_SIZE, 0, 0);
		RECT Status{};
		::GetWindowRect(m_hStatus, &Status);
		Client.bottom -= Status.bottom - Status.top;
	}
	Client.top += this->layout_notice_(Client);
	m_Splitter.MoveWindow(&Client, TRUE);
	m_DocumentPage.Layout();
	if (m_bD2DReady && m_EditorPane.IsWindow())
	{
		RECT Editor{};
		m_EditorPane.GetClientRect(&Editor);
		m_mainTarget.Resize(
			static_cast<UINT>((std::max)(1L, Editor.right - Editor.left)),
			static_cast<UINT>((std::max)(1L, Editor.bottom - Editor.top)));
	}
}

void C_MAIN::render_()
{
	if (!m_bD2DReady) { return; }
	if (!m_mainTarget.BeginDraw()) { return; }
	ID2D1DeviceContext* pDC = m_mainTarget.GetDC();
	pDC->Clear(d2d::ToColorF(0xFFF5F5F5));
	IDWriteTextFormat* pFormat = m_pApplication->TextEngine().GetFormat(L"맑은 고딕", 16.0f);
	ID2D1SolidColorBrush* pBrush = m_pApplication->BrushCache().GetBrush(0xFF202020);
	const D2D1_SIZE_F Size = m_mainTarget.GetSizeDips();
	if (pFormat && pBrush && Size.width > 0.0f && Size.height > 0.0f)
	{
		const D2D1_RECT_F TextFrame = D2D1::RectF(
			16.0f, 16.0f, (std::max)(16.0f, Size.width - 16.0f),
			(std::max)(16.0f, Size.height - 16.0f));
		pDC->DrawTextW(m_sTitle.c_str(), static_cast<UINT32>(m_sTitle.size()),
			pFormat, TextFrame, pBrush);
	}
	if (!m_mainTarget.EndDraw(1))
	{
		m_pApplication->BrushCache().OnDeviceLost();
		if (m_pApplication->D2DDevice().HandleDeviceLost()) { m_mainTarget.RecreateAfterDeviceLost(); }
	}
}

void C_MAIN::subscribe_change_bus_()
{
	if (!m_pApplication || m_ChangeSubscription != 0) { return; }
	m_ChangeSubscription = m_pApplication->ChangeBus().Subscribe(
		[this](const std::string& _sDocumentId) { this->on_document_changed_(_sDocumentId); });
}

void C_MAIN::unsubscribe_change_bus_()
{
	if (!m_pApplication || m_ChangeSubscription == 0) { return; }
	m_pApplication->ChangeBus().Unsubscribe(m_ChangeSubscription);
	m_ChangeSubscription = 0;
}

// 원본 apply_document_change(main_window.py:543~564) + _remove_page_after_change(:584~601).
void C_MAIN::on_document_changed_(const std::string& _sDocumentId)
{
	if (m_bCleaned || !m_pApplication) { return; }
	// 원본은 어느 문서가 바뀌었든 만들어 둔 문서 목록을 먼저 다시 읽는다.
	if (m_DocumentList.Hwnd()) { m_DocumentList.Refresh(); }
	if (!m_sDocumentId || *m_sDocumentId != _sDocumentId) { return; }
	const auto eChange = pynote::shell::ClassifyDocumentChange(
		m_pApplication->Repositories(), _sDocumentId);
	if (!eChange)
	{
		// 분류가 아니라 관측 실패다 - 살아 있는 페이지를 저장 없이 버리지 않는다.
		DBGPRINT(L"문서 변경 분류에 실패했습니다");
		return;
	}
	if (*eChange == pynote::shell::E_DOCUMENT_CHANGE::Alive)
	{
		this->update_title_();
		if (!m_bPublishingPageContentChange) { m_DocumentPage.Refresh(); }
		m_pApplication->PersistWindowState(m_Token, m_sWorkspaceId, m_sDocumentId);
		this->update_status_();
		return;
	}
	// save_ui_state 는 문서 행이 남아 있을 때만 참이다(RemovedSaveUi).
	if (*eChange == pynote::shell::E_DOCUMENT_CHANGE::RemovedSaveUi)
	{
		if (!m_DocumentPage.PersistState(m_Splitter.SplitSizesDip()))
		{
			DBGPRINT(L"소멸 문서의 UI 상태 저장에 실패했습니다");
		}
	}
	m_DocumentPage.Cleanup();
	this->refill_after_document_removal_();
}

// 원본 _handle_page_content_changed(main_window.py:1107~1115).
void C_MAIN::on_page_content_changed_()
{
	if (!m_bCleaned && m_pApplication && m_sDocumentId)
	{
		// 원본의 try/finally 등가 - 발행이 예외로 탈출해도 가드가 true 로 굳으면
		// 이 창의 페이지 재채움이 세션 내내 무력화된다.
		m_bPublishingPageContentChange = true;
		struct S_GUARD
		{
			bool& bFlag;
			~S_GUARD() { bFlag = false; }
		} Guard{ m_bPublishingPageContentChange };
		const bool bPublished = m_pApplication->PublishDocumentChange(*m_sDocumentId);
		if (!bPublished) { DBGPRINT(L"문서 변경 발행 뒤 소유 매핑 재계산에 실패했습니다"); }
	}
	// 저장이 끝나 깨끗해지면 초안 통지는 끝난 것이다(원본의 "저장됨" 이 덮는다).
	if (m_DraftNotice && !m_DocumentPage.HasDirtySession()) { m_DraftNotice.reset(); }
	this->update_status_();
}

void C_MAIN::update_title_()
{
	std::optional<std::wstring> sDocumentTitle;
	if (m_pApplication && m_sDocumentId)
	{
		const auto sTitle = m_pApplication->DocumentTitle(*m_sDocumentId);
		if (sTitle) { sDocumentTitle = wide(*sTitle); }
	}
	m_sTitle = pynote::shell::ComposeWindowTitle(sDocumentTitle);
	// 원본 _refresh_window_title: 결속 카드를 열어 두면 파일 이름이 앞에 선다.
	if (sDocumentTitle)
	{
		const std::wstring sFile = m_DocumentPage.BoundFileName();
		if (!sFile.empty()) { m_sTitle = sFile + L" — " + m_sTitle; }
	}
	if (::IsWindow(this->m_hWnd)) { this->SetWindowText(m_sTitle.c_str()); }
}

// 원본 _update_status(main_window.py:711~732). 문안 조립은 전부 seam 이 한다.
void C_MAIN::update_status_()
{
	if (!m_pApplication || !m_hStatus || !::IsWindow(m_hStatus)) { return; }
	this->forward_draft_notice_();
	std::wstring sText;
	if (!m_sDocumentId)
	{
		sText = pynote::shell::ComposeEmptyStatusText();
		m_sShownSaveState.clear();
	}
	else
	{
		const auto Stats = pynote::shell::CountActiveCards(
			m_pApplication->Repositories(), *m_sDocumentId);
		if (!Stats)
		{
			// 계수 실패를 0 으로 접으면 실패가 정상 상태로 위장된다 - 기존 문안을 둔다.
			DBGPRINT(L"상태 바 카드 계수에 실패했습니다");
			return;
		}
		m_sShownSaveState = this->save_state_text_();
		sText = pynote::shell::ComposeStatusText(Stats->nCards, Stats->nCodepoints, m_sShownSaveState);
	}
	::SendMessageW(m_hStatus, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(sText.c_str()));
}

// 원본 _update_status(main_window.py:716~) 는 세션이 있고 dirty 거나 저장 실패일 때만 편집기의 상태
// 문구를 싣는다. 초안 통지는 그 문구다.
std::wstring C_MAIN::save_state_text_() const
{
	const bool bSession = m_DocumentPage.HasSession();
	const bool bDirty = m_DocumentPage.HasDirtySession();
	const bool bCardFailed = m_DocumentPage.HasSaveFailed();
	if (bSession && m_DraftNotice)
	{
		const auto Session = m_pApplication->DraftCoordinator().Session(m_DraftNotice->sDraftId);
		if (Session && Session->sDocumentId == *m_sDocumentId &&
			(m_DraftNotice->bFailed || (bDirty && !bCardFailed)))
		{
			return(m_DraftNotice->sText);
		}
	}
	// 결속 파일의 상태 문구(쓰기 실패 등). 편집면 아래 상태 자리와 같은 문구다.
	if (const std::wstring& sFile = m_DocumentPage.FileStatusText(); !sFile.empty()) { return(sFile); }
	return(pynote::shell::ComposeSaveStateText(bSession, bDirty, bCardFailed));
}

// 문안이 바뀔 때만 다시 쓴다 - 타자마다 카드 계수 질의를 돌리지 않는다.
void C_MAIN::refresh_save_state_()
{
	if (m_bCleaned || !m_pApplication || !m_sDocumentId) { return; }
	this->forward_draft_notice_();
	if (this->save_state_text_() != m_sShownSaveState) { this->update_status_(); }
}

void C_MAIN::forward_draft_notice_()
{
	if (m_DraftNotice)
	{
		m_DocumentPage.SetDraftNotice(m_DraftNotice->sDraftId, m_DraftNotice->sText, m_DraftNotice->bFailed);
	}
	else { m_DocumentPage.SetDraftNotice({}, {}, false); }
}

// 원본 _sync_session - 새 편집은 "초안 보호됨" 을 "편집 중" 으로 되돌리고 실패 표시는 남긴다.
void C_MAIN::OnDraftEdited()
{
	if (m_DraftNotice && !m_DraftNotice->bFailed) { m_DraftNotice.reset(); }
	this->refresh_save_state_();
}

// 원본 _handle_draft_protected(card_editor.py:1307~) - 카드 저장 실패 표시는 덮지 않는다.
void C_MAIN::ShowDraftProtected(const std::string& _sDraftId, std::int64_t _nUpdatedAtUs)
{
	if (m_bCleaned || m_DocumentPage.HasSaveFailed()) { return; }
	const std::wstring sTime = pynote::shell::FormatClockTime(_nUpdatedAtUs);
	if (sTime.empty())
	{
		DBGPRINT(L"초안 보호 시각 변환에 실패했습니다");
		return;
	}
	m_DraftNotice = S_DRAFT_NOTICE{ _sDraftId, L"초안 보호됨 " + sTime, false };
	this->refresh_save_state_();
}

// 원본 _handle_draft_write_failed(card_editor.py:1330~).
void C_MAIN::ShowDraftWriteFailed(const std::string& _sDraftId, const std::wstring& _sMessage)
{
	if (m_bCleaned) { return; }
	m_DraftNotice = S_DRAFT_NOTICE{ _sDraftId, L"저장 실패 — 다시 시도: " + _sMessage, true };
	this->refresh_save_state_();
}

// 원본 event(WindowDeactivate) -> protect_open_pages_quietly. 전환은 막지 않는다.
void C_MAIN::protect_on_deactivate_()
{
	if (m_bCleaned) { return; }
	// 원본 protect_now 는 먼저 _sync_session 을 돌린다 - 앞선 "초안 보호됨" 은 "편집 중" 이 된다.
	if (m_DraftNotice && !m_DraftNotice->bFailed) { m_DraftNotice.reset(); }
	try
	{
		if (!this->Protect())
		{
			DBGPRINT(L"창 전환 전 recovery draft를 보호하지 못했습니다: document=%s",
				m_sDocumentId ? wide(*m_sDocumentId).c_str() : L"");
		}
	}
	catch (...)
	{
		DBGPRINT(L"창 비활성화 전 recovery draft 보호에 실패했습니다");
	}
	this->refresh_save_state_();
}

// 새 페이지를 세우지 못한 창은 문서를 쥐지 않는다 - 앞 문서 id 가 남으면 그 문서는 다시 열리지
// 않고(같은 문서 조기 반환), 새 id 가 남으면 빈 pane 이 그 문서를 점유한다.
void C_MAIN::abandon_document_()
{
	m_DocumentPage.Cleanup();
	m_sDocumentId.reset();
	m_pApplication->RebindWindowDocument(m_Token, std::nullopt);
	this->update_title_();
	this->update_status_();
}

// m_sDocumentId 의 페이지를 두 pane 에 세우고 창과 잇는다.
bool C_MAIN::open_page_()
{
	bind_card_list(m_DocumentPage, *m_pApplication);
	// 기동 복구의 처분과 "나중에" 억제는 앱이 쥔다(원본 main_window.py:493~497).
	m_DocumentPage.SetRecoveryState(m_pApplication->RecoveryState());
	// 원본 can_leave_editor(card_editor.py:514~517) - 먼저 저장하고 저장이 실패했을 때만 묻는다.
	auto LeavePrompt = [this](HWND _hEditor)
	{
		if (m_DocumentPage.Save()) { return(C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Save); }
		const auto& Ask = m_pApplication->Services().AskLeave;
		return(Ask ? Ask(_hEditor) : C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Cancel);
	};
	if (!m_DocumentPage.Init(
		m_hInst, m_LeftPane, m_EditorPane,
		m_pApplication->Database(), m_pApplication->Repositories(), m_pApplication->CardService(),
		m_pApplication->DraftCoordinator(), m_pApplication->SaveCoordinator(),
		m_sWorkspaceId, *m_sDocumentId, LeavePrompt))
	{
		return(false);
	}
	// 새 페이지는 영속된 다중 선택 값에서 시작한다(원본 apply_settings).
	if (m_hRuntimeMenu)
	{
		pynote::shell::SyncMultiSelection(
			m_pApplication->Settings(), m_hRuntimeMenu, m_DocumentPage);
	}
	// 편집면 글꼴·줄 간격도 영속값에서 시작한다(원본 apply_settings). 줄 바꿈은 저장하지 않고 새
	// 페이지는 메뉴 체크와 무관하게 켜진 채 선다(원본 실측) - 편집기 객체를 다시 쓰므로 여기서 켠다.
	{
		const auto& Settings = m_pApplication->Settings();
		std::wstring sFamily;
		double dLineSpacing = 1.0;
		static_cast<void>(Settings.GetString("editor/font_family", &sFamily));
		if (!Settings.GetDouble("editor/line_spacing", &dLineSpacing)) { dLineSpacing = 1.0; }
		m_DocumentPage.SetEditorDisplaySettings(
			sFamily, Settings.GetInt("editor/font_size", 11), dLineSpacing);
		m_DocumentPage.Editor().SetWrap(true);
	}
	// 카드 생성·저장 완료가 페이지 통지 콜백을 거쳐 앱 버스 발행으로 간다.
	m_DocumentPage.SetChangeNotifier([this]() { this->on_page_content_changed_(); });
	// 원본 _show_error(document_page.py) - 파일 드롭 실패는 이 창을 부모로 한 critical 상자다.
	m_DocumentPage.SetDropErrorReporter(
		[this](HWND, const std::wstring& _sTitle, const std::wstring& _sText)
		{
			const auto& Show = m_pApplication->Services().ShowMessage;
			if (Show) { Show(this->m_hWnd, _sTitle, _sText, MB_ICONERROR); }
		});
	// 카드 휴지통 대화상자와 완전 삭제 확인 상자.
	{
		const auto& Services = m_pApplication->Services();
		m_DocumentPage.SetCardTrashPrompts({ Services.RunCardTrashDialog,
			Services.DocumentPrompts.ConfirmDefaultNo, Services.DocumentPrompts.InputText });
	}
	// 이력 화면의 복구 확인 상자와 실패 알림.
	m_DocumentPage.SetHistoryBoxes(
		m_pApplication->Services().AskHistoryRestore, m_pApplication->Services().ShowHistoryFailure);
	// 카드 메뉴 "파일로 내보내기"(원본 cards_export_requested).
	m_DocumentPage.CardList().SetExportHandler([this](const std::vector<std::string>& _CardIds)
		{ this->export_cards_(_CardIds); });
	// 파일 결속 대화상자와 결속 상태 통지.
	{
		C_DOCUMENT_PAGE::S_FILE_PROMPTS Prompts = m_pApplication->Services().FilePrompts;
		const auto Show = m_pApplication->Services().ShowMessage;
		Prompts.ReportError = [Show](HWND _hOwner, const std::wstring& _sTitle, const std::wstring& _sText)
			{
				if (Show) { Show(_hOwner, _sTitle, _sText, MB_ICONERROR); }
			};
		m_DocumentPage.SetFilePrompts(std::move(Prompts));
		m_DocumentPage.SetFileStateNotifier([this]()
			{
				this->update_title_();
				this->refresh_save_state_();
			});
	}
	return(true);
}

// 앞 페이지를 정리한 창에 지정 문서를 다시 세운다(원본 _create_page + _apply_ui_state_to_page +
// _install_page + _save_workspace_from_ui).
bool C_MAIN::show_document_(const std::string& _sDocumentId)
{
	std::optional<std::pair<int, int>> SplitSizes;
	if (!m_pApplication->LoadDocumentSplit(m_sWorkspaceId, _sDocumentId, &SplitSizes))
	{
		this->abandon_document_();
		return(false);
	}
	// 페이지 생성은 편집면에 포커스를 주며 창까지 활성화한다. 다른 창에서 일하던 사용자의
	// 자리를 빼앗지 않도록 되돌린다(원본 setFocus 는 비활성 창을 활성화하지 않는다).
	const HWND hOtherFocus = ::GetFocus();
	const bool bOtherWindow = hOtherFocus && hOtherFocus != this->m_hWnd &&
		!::IsChild(this->m_hWnd, hOtherFocus);
	m_Splitter.SetSplitSizesDip(SplitSizes);
	m_sDocumentId = _sDocumentId;
	if (!this->open_page_())
	{
		this->abandon_document_();
		return(false);
	}
	if (bOtherWindow && ::IsWindow(hOtherFocus)) { ::SetFocus(hOtherFocus); }
	if (!m_pApplication->RebindWindowDocument(m_Token, m_sDocumentId))
	{
		DBGPRINT(L"창의 소유 문서 등록 갱신에 실패했습니다");
	}
	m_pApplication->PersistWindowState(m_Token, m_sWorkspaceId, m_sDocumentId);
	this->update_title_();
	this->layout_children();
	return(true);
}

// 원본 _refill_after_document_removal(main_window.py:603~) - 시스템 주도 회수로
// 비워진 창을 즉시 입력 가능한 문서로 다시 채운다.
bool C_MAIN::refill_after_document_removal_()
{
	if (!m_pApplication) { return(false); }
	const auto sRefillId = m_pApplication->ChooseRefillDocument(m_Token);
	if (!sRefillId)
	{
		m_sDocumentId.reset();
		m_pApplication->RebindWindowDocument(m_Token, std::nullopt);
		this->update_title_();
		this->update_status_();
		return(false);
	}
	if (!this->show_document_(*sRefillId))
	{
		DBGPRINT(L"재채움 페이지 생성에 실패했습니다");
		return(false);
	}
	// 발행 트리거 - 창의 문서 재채움이다. 발행을 시작한 창은 재진입 가드 덕에 방금 만든
	// 페이지를 다시 읽지 않고, 상태 바 갱신은 그 안에서 함께 돈다.
	this->on_page_content_changed_();
	return(true);
}

bool C_MAIN::OpenDocumentLocal(const std::string& _sDocumentId)
{
	if (m_bCleaned || !m_pApplication) { return(false); }
	if (m_sDocumentId == _sDocumentId)
	{
		::SetFocus(m_DocumentPage.EditorHwnd());
		return(true);
	}
	if (m_sDocumentId && !this->ApproveDocumentLeave()) { return(false); }
	if (pynote::shell::ClassifyDocumentChange(m_pApplication->Repositories(), _sDocumentId) !=
		pynote::shell::E_DOCUMENT_CHANGE::Alive)
	{
		return(false);
	}
	const std::optional<std::string> sPrevious = m_sDocumentId;
	if (sPrevious && !m_DocumentPage.PersistState(m_Splitter.SplitSizesDip()))
	{
		DBGPRINT(L"닫는 문서의 UI 상태 저장에 실패했습니다");
	}
	m_DocumentPage.Cleanup();
	const bool bOpened = this->show_document_(_sDocumentId);
	if (!bOpened)
	{
		DBGPRINT(L"요청한 문서의 페이지 생성에 실패해 앞 문서로 되돌립니다");
		m_DocumentPage.Cleanup();
		if (!sPrevious || !this->show_document_(*sPrevious)) { return(false); }
	}
	::SetFocus(m_DocumentPage.EditorHwnd());
	this->update_status_();
	return(bOpened);
}

bool C_MAIN::OpenCard(const std::string& _sCardId)
{
	return(!m_bCleaned && m_DocumentPage.OpenCard(_sCardId));
}

bool C_MAIN::ApproveDocumentLeave()
{
	return(this->Protect() &&
		this->RequestLeave() != pynote::core::application::E_LEAVE_RESULT::Denied);
}

bool C_MAIN::Init(
	HINSTANCE _hInstance, CApplication* _pApplication,
	pynote::core::application::WINDOW_TOKEN _Token,
	std::string _sWorkspaceId, std::optional<std::string> _sDocumentId,
	std::wstring _sTitle, bool _bAllowLegacyGeometryFallback)
{
	m_hInst = _hInstance;
	m_pApplication = _pApplication;
	m_Token = _Token;
	m_sWorkspaceId = std::move(_sWorkspaceId);
	m_sDocumentId = std::move(_sDocumentId);
	m_sTitle = std::move(_sTitle);
	if (!m_pApplication || m_Token == 0 || m_sWorkspaceId.empty() || !m_sDocumentId) { return(false); }
	std::optional<std::pair<int, int>> SplitSizes;
	if (!m_pApplication->LoadDocumentSplit(m_sWorkspaceId, *m_sDocumentId, &SplitSizes)) { return(false); }
	m_Splitter.SetSplitSizesDip(SplitSizes);
	if (nullptr == this->CreateEx()) { return(false); }
	bool bMaximized = false;
	if (!this->restore_geometry(_bAllowLegacyGeometryFallback, &bMaximized))
	{
		this->DestroyWindow();
		return(false);
	}
	this->ShowWindow(bMaximized ? SW_SHOWMAXIMIZED : m_pApplication->Services().nShowCommand);
	this->UpdateWindow();
	return(true);
}

bool C_MAIN::Protect()
{
	const bool bProtected = m_DocumentPage.Protect();
	if (!bProtected)
	{
		// 원본 protect_now: 조합 중 거부는 "저장 실패" 상태를 세운다(card_editor.py:559~565). 상자는 없다.
		if (const auto sDraftId = m_DocumentPage.ComposingDraftId())
		{
			m_DraftNotice = S_DRAFT_NOTICE{ *sDraftId, L"저장 실패 — 한글 IME 조합을 확정한 뒤 다시 시도", true };
			this->refresh_save_state_();
		}
	}
	return(bProtected);
}

pynote::core::application::E_LEAVE_RESULT C_MAIN::RequestLeave()
{
	// 창 닫기·앱 종료 참가자의 이탈 단계는 승인만이다(원본 closeEvent: can_leave_open_pages 뒤
	// persist_open_page_ui_states) - 세션 해제는 persist 뒤 Cleanup 이 맡는다.
	const auto eResult = m_DocumentPage.CanLeave();
	// 거부는 편집 중이거나 저장에 실패한 세션이 남았다는 뜻이다. 상태 바가 앞서 적은
	// "모든 변경 저장됨" 을 그대로 두지 않는다(원본은 편집기 상태 신호가 갱신한다).
	if (eResult == pynote::core::application::E_LEAVE_RESULT::Denied) { this->update_status_(); }
	return(eResult);
}

bool C_MAIN::PersistState()
{
	// 문서가 없는 창은 적을 UI 상태가 없다 - 실패로 치면 그 창은 닫히지 않는다.
	const bool bPage = !m_sDocumentId || m_DocumentPage.PersistState(m_Splitter.SplitSizesDip());
	const bool bSession = this->PersistSessionState();
	return(bPage && bSession);
}

bool C_MAIN::PersistSessionState()
{
	const bool bWorkspace = m_pApplication &&
		m_pApplication->PersistWindowState(m_Token, m_sWorkspaceId, m_sDocumentId);
	const bool bGeometry = this->save_geometry();
	return(bWorkspace && bGeometry);
}

bool C_MAIN::Cleanup()
{
	if (m_bCleaned) { return(true); }
	// 창은 파괴 전에 구독을 해제한다(PLAN-W3-0042).
	this->unsubscribe_change_bus_();
	const bool bPage = m_DocumentPage.Cleanup();
	m_DocumentList.Destroy();
	m_bD2DReady = false;
	m_mainTarget.Shutdown();
	if (m_hRuntimeMenu)
	{
		if (::GetMenu(this->m_hWnd) == m_hRuntimeMenu) { ::SetMenu(this->m_hWnd, nullptr); }
		::DestroyMenu(m_hRuntimeMenu);
		m_hRuntimeMenu = nullptr;
	}
	m_hStatus = nullptr;
	m_bCleaned = true;
	return(bPage);
}

void C_MAIN::DestroyNative()
{
	if (::IsWindow(this->m_hWnd)) { this->DestroyWindow(); }
}

void C_MAIN::CleanupEmptyCardBeforeExit()
{
	if (m_bCleaned) { return; }
	try
	{
		if (!m_DocumentPage.CleanupEmptyCardBeforeExit())
		{
			DBGPRINT(L"빈 카드 정리에 실패했지만 닫기를 계속합니다");
		}
	}
	catch (...) { DBGPRINT(L"창 종료 전 빈 카드 정리 중 예외가 났지만 닫기를 계속합니다"); }
}

bool C_MAIN::PreTranslateMessage(MSG* _pMessage)
{
	return(m_DocumentPage.PreTranslateMessage(_pMessage));
}

LRESULT C_MAIN::OnCreate(UINT, WPARAM, LPARAM, BOOL& _bHandled)
{
	this->SetWindowText(m_sTitle.c_str());
	const HMENU hResourceMenu = this->GetMenu();
	m_hRuntimeMenu = pynote::shell::CreateRuntimeMenu();
	if (!m_hRuntimeMenu || !::SetMenu(this->m_hWnd, m_hRuntimeMenu))
	{
		return(-1);
	}
	if (hResourceMenu && hResourceMenu != m_hRuntimeMenu) { ::DestroyMenu(hResourceMenu); }
	HICON hIcon = reinterpret_cast<HICON>(::LoadImageW(m_hInst, MAKEINTRESOURCEW(IDI_NOTEEX), IMAGE_ICON,
		::GetSystemMetrics(SM_CXICON), ::GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
	if (hIcon) { this->SetIcon(hIcon, TRUE); }
	HICON hIconSmall = reinterpret_cast<HICON>(::LoadImageW(m_hInst, MAKEINTRESOURCEW(IDI_SMALL), IMAGE_ICON,
		::GetSystemMetrics(SM_CXSMICON), ::GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
	if (hIconSmall) { this->SetIcon(hIconSmall, FALSE); }
	this->ModifyStyle(0, WS_CLIPCHILDREN);

	RECT Empty{};
	if (nullptr == m_Splitter.Create(
		this->m_hWnd, Empty, nullptr, WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS))
	{
		return(-1);
	}
	m_LeftPane.Initialize(this, false);
	m_EditorPane.Initialize(this, true);
	// 페이지 실자식(목록·편집기·찾기/바꾸기·이력)이 pane 을 채우므로 WS_CLIPCHILDREN 이
	// 없으면 pane 배경 페인트(D2D render_ 포함)가 자식 표면을 덮어 그린다.
	if (nullptr == m_LeftPane.Create(
		m_Splitter, Empty, nullptr, WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
		0, LEFT_PANE_ID) ||
		nullptr == m_EditorPane.Create(
			m_Splitter, Empty, nullptr, WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
			0, EDITOR_PANE_ID))
	{
		return(-1);
	}
	m_Splitter.SetSplitterPanes(m_LeftPane, m_EditorPane, false);
	m_Splitter.SetDpi(::GetDpiForWindow(this->m_hWnd), false);
	m_hStatus = ::CreateWindowExW(0, STATUSCLASSNAMEW, L"준비",
		WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP, 0, 0, 0, 0,
		this->m_hWnd, reinterpret_cast<HMENU>(IDC_MAIN_STATUS), m_hInst, nullptr);
	if (!m_hStatus || !this->open_page_())
	{
		return(-1);
	}
	this->subscribe_change_bus_();
	this->update_title_();
	this->update_status_();
	this->layout_children();
	if (m_mainTarget.Initialize(&m_pApplication->D2DDevice(), m_EditorPane)) { m_bD2DReady = true; }
	// 원본은 창마다 생성 끝에 부른다 - 설정을 처음 본 창 하나만 띠를 띄운다.
	this->show_first_run_(false);
	_bHandled = FALSE;
	return(0);
}

LRESULT C_MAIN::OnClose(UINT, WPARAM, LPARAM, BOOL& _bHandled)
{
	_bHandled = TRUE;
	if (m_pApplication) { m_pApplication->RequestCloseWindow(m_Token); }
	return(0);
}

LRESULT C_MAIN::OnDestroy(UINT, WPARAM, LPARAM, BOOL& _bHandled)
{
	this->Cleanup();
	_bHandled = TRUE;
	return(0);
}

LRESULT C_MAIN::OnNcDestroy(UINT, WPARAM, LPARAM, BOOL& _bHandled)
{
	// 생성 실패 경로(Init 의 DestroyWindow)는 Cleanup 을 거치지 않는다 - HWND 가 죽는
	// 모든 경로가 지나는 이 지점에서 해제해야 버스에 죽은 this 캡처가 남지 않는다.
	// 정상 종료는 Cleanup 이 먼저 해제하므로 토큰 0 재해제는 무해하다(멱등).
	this->unsubscribe_change_bus_();
	if (m_pApplication) { m_pApplication->NotifyWindowNcDestroy(m_Token); }
	_bHandled = FALSE;
	return(0);
}

LRESULT C_MAIN::OnActivate(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled)
{
	if (LOWORD(_wParam) != WA_INACTIVE && m_pApplication)
	{
		m_pApplication->NotifyWindowActivated(m_Token);
		// 원본 sync_device_settings(WindowActivate): 다른 창이 바꾼 장치 설정을 이 창의
		// 메뉴 표시와 카드 목록에 맞춘다. 단일 인스턴스라 설정 객체를 공유하므로 파일 재읽기는 없다.
		if (m_hRuntimeMenu)
		{
			pynote::shell::SyncMultiSelection(
				m_pApplication->Settings(), m_hRuntimeMenu, m_DocumentPage);
		}
	}
	if (LOWORD(_wParam) == WA_INACTIVE)
	{
		const HWND hFocus = ::GetFocus();
		if (hFocus && ::IsChild(this->m_hWnd, hFocus)) { m_hLastFocus = hFocus; }
		this->protect_on_deactivate_();
	}
	_bHandled = FALSE;
	return(0);
}

// 원본의 세션 종료에는 commitDataRequest 처리기가 없어 WM_QUERYENDSESSION 은 그대로 승인되고,
// WM_ENDSESSION(참) 에서 aboutToQuit -> prepare_shutdown 이 돈다. closeEvent 도 질문도 없다.
LRESULT C_MAIN::OnEndSession(UINT, WPARAM _wParam, LPARAM, BOOL&)
{
	if (_wParam != FALSE && m_pApplication) { m_pApplication->EndSession(); }
	return(0);
}

LRESULT C_MAIN::OnSetFocus(UINT, WPARAM, LPARAM, BOOL&)
{
	// 활성화의 기본 처리는 프레임에 포커스를 준다. 원본(Qt)처럼 마지막 위젯으로 돌려준다.
	const bool bLast = m_hLastFocus && ::IsChild(this->m_hWnd, m_hLastFocus)
		&& ::IsWindowVisible(m_hLastFocus) && ::IsWindowEnabled(m_hLastFocus);
	const HWND hTarget = bLast ? m_hLastFocus : m_DocumentPage.EditorHwnd();
	if (hTarget) { ::SetFocus(hTarget); }
	return(0);
}

LRESULT C_MAIN::OnSize(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled)
{
	if (_wParam != SIZE_MINIMIZED)
	{
		this->layout_children();
		this->render_();
	}
	_bHandled = FALSE;
	return(0);
}

LRESULT C_MAIN::OnDpiChanged(UINT, WPARAM _wParam, LPARAM _lParam, BOOL& _bHandled)
{
	const UINT nDpi = HIWORD(_wParam);
	if (m_bD2DReady) { m_mainTarget.SetDpi(static_cast<float>(nDpi)); }
	m_Splitter.SetDpi(nDpi, false);
	const auto* pSuggested = reinterpret_cast<const RECT*>(_lParam);
	if (pSuggested)
	{
		::SetWindowPos(this->m_hWnd, nullptr, pSuggested->left, pSuggested->top,
			pSuggested->right - pSuggested->left, pSuggested->bottom - pSuggested->top,
			SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOZORDER);
	}
	this->layout_children();
	_bHandled = TRUE;
	return(0);
}

LRESULT C_MAIN::OnPaint(UINT, WPARAM, LPARAM, BOOL&)
{
	CPaintDC Dc(this->m_hWnd);
	RECT Client{};
	this->GetClientRect(&Client);
	Dc.FillSolidRect(&Client, ::GetSysColor(COLOR_WINDOW));
	// 안내 띠의 안쪽 여백(원본 padding 8px)은 창이 칠한다.
	if (m_hNotice && m_Splitter.IsWindow())
	{
		RECT Panes{};
		m_Splitter.GetWindowRect(&Panes);
		::MapWindowPoints(nullptr, this->m_hWnd, reinterpret_cast<POINT*>(&Panes), 2);
		Client.bottom = Panes.top;
		Dc.FillSolidRect(&Client, ::GetSysColor(COLOR_BTNFACE));
	}
	return(0);
}

LRESULT C_MAIN::OnResetGeometry(WORD, WORD, HWND, BOOL&)
{
	if (pynote::shell::ResetWindowGeometry(this->m_hWnd)) { this->save_geometry(); }
	return(0);
}

LRESULT C_MAIN::OnNewWindow(WORD, WORD, HWND, BOOL&)
{
	if (m_pApplication) { m_pApplication->CreateMainWindow(); }
	return(0);
}

LRESULT C_MAIN::OnNewDocument(WORD, WORD, HWND, BOOL&)
{
	if (m_pApplication) { m_pApplication->CreateDocumentInNewWindow(); }
	return(0);
}

// 원본 _open_document_list - 처음 열 때 만들고 열 때마다 표시 설정을 입힌 뒤 다시 읽어 띄운다.
LRESULT C_MAIN::OnDocumentList(WORD, WORD, HWND, BOOL&)
{
	if (!m_pApplication) { return(0); }
	if (!m_DocumentList.Hwnd() && !m_pApplication->InitializeDocumentList(m_Token, m_DocumentList))
	{
		DBGPRINT(L"문서 목록 창을 만들지 못했습니다");
		return(0);
	}
	std::wstring sFormat;
	std::wstring sZone;
	const auto& Settings = m_pApplication->Settings();
	if (!Settings.GetString("display/time_format", &sFormat)) { sFormat = L"yyyy-MM-dd HH:mm"; }
	if (!Settings.GetString("display/timezone", &sZone)) { sZone = L"system"; }
	m_DocumentList.ApplyDisplaySettings(sFormat, sZone);
	m_DocumentList.Open();
	return(0);
}

LRESULT C_MAIN::OnGlobalSearch(WORD, WORD, HWND, BOOL&)
{
	if (m_pApplication) { m_pApplication->ShowSearchDialog(this->m_hWnd); }
	return(0);
}

LRESULT C_MAIN::OnImportText(WORD, WORD, HWND, BOOL&)
{
	if (m_pApplication) { m_pApplication->ShowImportDialog(m_Token); }
	return(0);
}

LRESULT C_MAIN::OnSaveCard(WORD, WORD, HWND, BOOL&)
{
	m_DocumentPage.Save(true);
	// 실패한 저장은 발행이 없으므로 여기서 문안을 맞춘다.
	this->refresh_save_state_();
	return(0);
}

// 원본 _open_file(main_window.py).
LRESULT C_MAIN::OnOpenFile(WORD, WORD, HWND, BOOL&)
{
	if (!m_pApplication) { return(0); }
	const S_APPLICATION_SERVICES& Services = m_pApplication->Services();
	if (!m_sDocumentId)
	{
		if (Services.ShowMessage) { Services.ShowMessage(this->m_hWnd, L"파일 열기", L"활성 문서가 없습니다.", MB_ICONWARNING); }
		return(0);
	}
	if (!Services.PickOpenPath) { return(0); }
	const std::optional<std::wstring> sPath = Services.PickOpenPath(this->m_hWnd);
	if (sPath) { this->OpenFilePath(*sPath); }
	return(0);
}

bool C_MAIN::OpenFilePath(const std::wstring& _sPath)
{
	if (m_bCleaned || !m_pApplication || !m_sDocumentId || _sPath.empty()) { return(false); }
	const int nSize = ::WideCharToMultiByte(CP_UTF8, 0, _sPath.data(), static_cast<int>(_sPath.size()),
		nullptr, 0, nullptr, nullptr);
	std::string sUtf8(static_cast<std::size_t>((std::max)(0, nSize)), '\0');
	::WideCharToMultiByte(CP_UTF8, 0, _sPath.data(), static_cast<int>(_sPath.size()),
		sUtf8.data(), nSize, nullptr, nullptr);
	std::string sResolved;
	std::string sPathKey;
	if (!pynote::platform::ResolveBindingPath(sUtf8, &sResolved, &sPathKey)) { return(false); }
	auto& Repositories = m_pApplication->Repositories();
	pynote::core::domain::S_FILE_BINDING Binding;
	const auto eFound = Repositories.FindActiveBindingByPath(sPathKey, &Binding);
	if (eFound == pynote::core::storage::E_REPO_RESULT::Ok)
	{
		// 이미 결속된 카드는 새로 만들지 않고 소유 문서에서 연다(원본 _open_bound_card).
		pynote::core::domain::S_CARD Card;
		return(Repositories.GetCard(Binding.sCardId, &Card) == pynote::core::storage::E_REPO_RESULT::Ok &&
			!Card.nDeletedAtUs && m_pApplication->OpenSearchResult(m_Token, Card.sDocumentId, Card.sId));
	}
	return(eFound == pynote::core::storage::E_REPO_RESULT::NotFound && m_DocumentPage.OpenFile(_sPath));
}

// 원본 _save_active_card_as.
LRESULT C_MAIN::OnSaveCardAs(WORD, WORD, HWND, BOOL&)
{
	if (m_sDocumentId)
	{
		m_DocumentPage.SaveAs();
		this->refresh_save_state_();
	}
	return(0);
}

// 원본 _unbind_active_file.
LRESULT C_MAIN::OnUnbindFile(WORD, WORD, HWND, BOOL&)
{
	if (!m_pApplication || !m_sDocumentId || m_DocumentPage.UnbindFile()) { return(0); }
	const S_APPLICATION_SERVICES& Services = m_pApplication->Services();
	if (Services.ShowMessage)
	{
		Services.ShowMessage(this->m_hWnd, L"파일 연결 끊기", L"결속된 파일이 없습니다.", MB_ICONINFORMATION);
	}
	return(0);
}

LRESULT C_MAIN::OnFind(WORD, WORD, HWND, BOOL&)
{
	m_DocumentPage.ShowFind(false);
	return(0);
}

LRESULT C_MAIN::OnReplace(WORD, WORD, HWND, BOOL&)
{
	m_DocumentPage.ShowFind(true);
	return(0);
}

LRESULT C_MAIN::OnCardList(WORD, WORD, HWND, BOOL&)
{
	// 원본 card_list_action -> _focus_card_list.
	m_DocumentPage.BackToList();
	this->refresh_save_state_();
	return(0);
}

LRESULT C_MAIN::OnHistory(WORD, WORD, HWND, BOOL&)
{
	m_DocumentPage.ShowHistory();
	return(0);
}

LRESULT C_MAIN::OnBack(WORD, WORD, HWND, BOOL&)
{
	// 원본 back_action(Esc·Alt+Left) -> _focus_card_list. 카드 목록 명령과 같은 처분이다.
	m_DocumentPage.BackToList();
	this->refresh_save_state_();
	return(0);
}

LRESULT C_MAIN::OnThemeChange(UINT _uMessage, WPARAM, LPARAM, BOOL& _bHandled)
{
	// 시스템 색·테마 통지는 최상위 창만 받으므로 페이지 자식에 넘긴다.
	m_DocumentPage.ForwardThemeChange(_uMessage);
	_bHandled = FALSE;
	return(0);
}

LRESULT C_MAIN::OnMultiSelection(WORD, WORD, HWND, BOOL&)
{
	if (m_pApplication && m_hRuntimeMenu)
	{
		pynote::shell::ToggleMultiSelection(
			m_pApplication->Settings(), m_hRuntimeMenu, m_DocumentPage);
	}
	return(0);
}

LRESULT C_MAIN::OnFocusMode(WORD, WORD, HWND, BOOL&)
{
	m_bFocusMode = !m_bFocusMode;
	if (!pynote::shell::ApplyFocusMode(
		this->m_hWnd, m_hRuntimeMenu, m_hStatus, m_DocumentList.Hwnd(), m_bFocusMode))
	{
		m_bFocusMode = !m_bFocusMode;
		return(0);
	}
	this->layout_children();
	return(0);
}

// 원본 _open_settings -> exec(). 저장하면 settings_applied 가 창이 닫히기 전에 이 창에 반영한다.
LRESULT C_MAIN::OnSettings(WORD, WORD, HWND, BOOL&)
{
	if (!m_pApplication) { return(0); }
	const S_APPLICATION_SERVICES& Services = m_pApplication->Services();
	if (!Services.RunSettingsDialog) { return(0); }
	pynote::shell::S_SETTINGS_DIALOG_PORTS Ports;
	pynote::shell::BindDataPolicy(Ports, m_pApplication->Database());
	Ports.PickFolder = Services.PickFolder;
	Ports.ReportError = [](const std::wstring& _sMessage)
	{
		DBGPRINT(L"설정 창 오류: %s", _sMessage.c_str());
	};
	Ports.SettingsApplied = [this]() { this->apply_device_settings_(); };
	C_SETTINGS_DIALOG Dialog(m_pApplication->Settings(), std::move(Ports));
	Services.RunSettingsDialog(Dialog, m_hInst, this->m_hWnd);
	return(0);
}

void C_MAIN::apply_device_settings_()
{
	if (m_bCleaned || !m_pApplication) { return; }
	const auto& Settings = m_pApplication->Settings();
	std::wstring sFormat;
	std::wstring sZone;
	if (m_DocumentList.Hwnd())
	{
		if (!Settings.GetString("display/time_format", &sFormat)) { sFormat = L"yyyy-MM-dd HH:mm"; }
		if (!Settings.GetString("display/timezone", &sZone)) { sZone = L"system"; }
		m_DocumentList.ApplyDisplaySettings(sFormat, sZone);
	}
	if (m_hRuntimeMenu)
	{
		pynote::shell::ApplyMultiSelectionMenuState(
			m_hRuntimeMenu, pynote::shell::ReadMultiSelectionSetting(Settings));
	}
	if (!m_sDocumentId) { return; }

	// 아래는 원본 DocumentPage.apply_settings(document_page.py:564~600)의 차례다.
	const auto Policy = pynote::shell::LoadDataPolicy(m_pApplication->Database());
	if (Policy) { m_DocumentPage.SetPreviewLineCount(Policy->nPreviewLines); }
	m_DocumentPage.SetMultiSelectionEnabled(pynote::shell::ReadMultiSelectionSetting(Settings));
	// 원본의 초안 조정자는 페이지마다 있고 여기는 앱에 하나다 - 저장하면 모든 창에 바로 먹는다.
	if (Policy) { m_pApplication->DraftCoordinator().SetIdleMs(Policy->nDraftIdleMs); }
	std::wstring sFamily;
	double dLineSpacing = 1.0;
	static_cast<void>(Settings.GetString("editor/font_family", &sFamily));
	if (!Settings.GetDouble("editor/line_spacing", &dLineSpacing)) { dLineSpacing = 1.0; }
	m_DocumentPage.SetEditorDisplaySettings(
		sFamily, Settings.GetInt("editor/font_size", 11), dLineSpacing);
	S_CARD_LIST_DISPLAY Display;
	if (Settings.GetString("display/time_format", &sFormat) && !sFormat.empty()) { Display.sTimeFormat = sFormat; }
	if (Settings.GetString("display/timezone", &sZone) && !sZone.empty()) { Display.sTimeZone = sZone; }
	m_DocumentPage.SetDisplaySettings(Display);
}

// 원본 wrap_action(main_window.py:891~895) -> _set_editor_wrap. 저장하지 않는다.
LRESULT C_MAIN::OnWrap(WORD, WORD, HWND, BOOL&)
{
	if (!m_hRuntimeMenu) { return(0); }
	const bool bWrap =
		(::GetMenuState(m_hRuntimeMenu, IDM_EDITOR_WRAP, MF_BYCOMMAND) & MF_CHECKED) == 0;
	::CheckMenuItem(m_hRuntimeMenu, IDM_EDITOR_WRAP, MF_BYCOMMAND | (bWrap ? MF_CHECKED : MF_UNCHECKED));
	if (m_sDocumentId) { m_DocumentPage.Editor().SetWrap(bWrap); }
	return(0);
}

LRESULT C_MAIN::OnMenuExit(WORD, WORD, HWND, BOOL&)
{
	if (m_pApplication) { m_pApplication->RequestApplicationQuit(); }
	return(0);
}

LRESULT C_MAIN::OnMenuAbout(WORD, WORD, HWND, BOOL&)
{
	if (m_pApplication && m_pApplication->Services().ShowAbout)
	{
		m_pApplication->Services().ShowAbout(this->m_hWnd);
	}
	return(0);
}
