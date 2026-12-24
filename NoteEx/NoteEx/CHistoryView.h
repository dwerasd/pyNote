#pragma once

// 원본 ui/panels/history_view.py 의 HistoryView 를 자기완결 자식 창으로 옮긴 것이다. 문서
// 이벤트·카드 리비전 탭, 복구 버튼, 본문 미리보기, 차이 보기를 한 창에서 소유한다. 애플리케이션
// 객체 없이 서비스와 콜백만 주입받으므로 시험이 테스트 창에 그대로 띄운다.
// 메시지 상자 두 개(복구 확인·복구 실패)는 주입 함수이며 기본값이 없다 - 제품 배선이
// MakeHistoryRestoreConfirm()/MakeHistoryFailureNotice() 를 건다.

#include <windows.h>

#include "pynote/core/application/history_service.h"
#include "pynote/core/application/window_lifecycle.h"
#include "pynote/core/domain/time_zone_resolver.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pynote::core::application { struct S_SAVE_CONFLICT; }
namespace pynote::core::storage { class C_DATABASE; }

// 본문·목록·라벨의 색이다. 차이 보기의 강조색 네 개는 원본이 고정값이라 여기에 없다.
struct S_HISTORY_PALETTE
{
	COLORREF nWindow{ 0 };			// 창 배경
	COLORREF nWindowText{ 0 };		// 라벨 글자
	COLORREF nBase{ 0 };			// 목록·본문 배경
	COLORREF nText{ 0 };			// 목록·본문 글자
	COLORREF nPlaceholder{ 0 };		// 빈 본문 안내 글자

	bool operator==(const S_HISTORY_PALETTE&) const = default;
};

// 원본 앱의 Qt windows11 팔레트 실측값(밝게/어둡게)과 현재 시스템 색이다.
S_HISTORY_PALETTE LightHistoryPalette() noexcept;
S_HISTORY_PALETTE DarkHistoryPalette() noexcept;
S_HISTORY_PALETTE SystemHistoryPalette() noexcept;

// 원본 QMessageBox.question/critical 의 대응이다. 확인 상자는 [예]가 기본 버튼이고 Esc 는 [아니오]다.
std::function<bool(HWND, const std::wstring&, const std::wstring&)> MakeHistoryRestoreConfirm();
std::function<void(HWND, const std::wstring&, const std::wstring&)> MakeHistoryFailureNotice();

// 원본 DocumentPage._can_run_destructive_command -> CardEditor.can_leave_editor(protect_now=True).
// 더티 세션만 초안 보호 뒤 조용히 저장하고, 저장이 실패할 때만 닫기 선택(CanLeave)을 묻는다.
// Page 는 HasDirtySession/Protect/Save/CanLeave 를 가진 형(C_DOCUMENT_PAGE)이다.
template <class Page>
std::function<bool()> MakeHistoryLeavePreflight(Page& _Page)
{
	return([&_Page]() -> bool {
		if (!_Page.HasDirtySession()) { return(true); }
		if (!_Page.Protect()) { return(false); }
		if (_Page.Save()) { return(true); }
		return(_Page.CanLeave() != pynote::core::application::E_LEAVE_RESULT::Denied);
	});
}

class C_HISTORY_VIEW final
{
public:
	using DestructivePreflight = std::function<bool()>;
	using RestoreConfirm = std::function<bool(HWND, const std::wstring& _sTitle, const std::wstring& _sText)>;
	using FailureNotice = std::function<void(HWND, const std::wstring& _sTitle, const std::wstring& _sText)>;
	using CardRestored = std::function<void(const pynote::core::domain::S_CARD&)>;
	using RestoreFailed = std::function<void(const std::wstring&)>;
	using BackRequest = std::function<void()>;
	using DiffFunction = std::function<pynote::core::domain::S_TEXT_DIFF(const std::string&, const std::string&)>;

	// 원본 _ASYNC_DIFF_BYTES: 두 본문의 UTF-8 바이트 합이 이 이상이면 작업 스레드에서 계산한다.
	static constexpr std::size_t ASYNC_DIFF_BYTES = 512'000;
	static constexpr int TAB_EVENTS = 0;
	static constexpr int TAB_REVISIONS = 1;

	C_HISTORY_VIEW();
	~C_HISTORY_VIEW();
	C_HISTORY_VIEW(const C_HISTORY_VIEW&) = delete;
	C_HISTORY_VIEW& operator=(const C_HISTORY_VIEW&) = delete;

	// _hParent 의 자식으로 만든다. 처음에는 숨김이며 크기는 호출자가 MoveWindow 로 준다.
	bool Create(HINSTANCE _hInstance, HWND _hParent,
		pynote::core::application::C_HISTORY_SERVICE& _Service,
		pynote::core::storage::C_DATABASE& _Database);
	void Destroy();
	HWND Hwnd() const noexcept { return(m_hWnd); }

	void SetDestructivePreflight(DestructivePreflight _Preflight) { m_Preflight = std::move(_Preflight); }
	void SetRestoreConfirm(RestoreConfirm _Confirm) { m_Confirm = std::move(_Confirm); }
	void SetFailureNotice(FailureNotice _Notice) { m_FailureNotice = std::move(_Notice); }
	void SetCardRestored(CardRestored _Callback) { m_CardRestored = std::move(_Callback); }
	void SetRestoreFailed(RestoreFailed _Callback) { m_RestoreFailed = std::move(_Callback); }
	// 콜백이 있으면 PreTranslateMessage 가 Esc/Alt+Left 를 소비해 부른다(없으면 액셀러레이터로 흘린다).
	void SetBackRequest(BackRequest _Callback) { m_BackRequest = std::move(_Callback); }
	// 시험 자리: 계산 함수와 비동기 임계값을 바꾼다(원본 시험의 monkeypatch 대응).
	void SetDiffFunction(DiffFunction _Diff);
	void SetAsyncDiffThreshold(std::size_t _nBytes) noexcept { m_nAsyncBytes = _nBytes; }
	// 이벤트·리비전 시각의 현지 변환기다. 기본은 시스템 현지 시간대다.
	void SetTimeZoneResolver(pynote::core::domain::SystemTimeZoneResolver _Resolver);

	// 원본 set_document / set_card / set_pending_card / refresh. 조회가 실패하면 목록을 두고 false 다.
	bool SetDocument(const std::string& _sDocumentId);
	bool SetCard(const std::string& _sCardId);
	void SetPendingCard(const std::string& _sCardId);
	bool Refresh();
	// 원본 show_save_conflict - 편집기의 save_conflict 신호가 닿는 자리다.
	void ShowSaveConflict(const pynote::core::application::S_SAVE_CONFLICT& _Conflict);
	// 원본 restore_selected. 확인 상자 없이 사전 점검·복구·갱신까지만 한다.
	bool RestoreSelected(pynote::core::application::S_RESTORE_RESULT* _pOut, std::wstring* _pError);
	// 버튼 경로(_confirm_restore): 확인 -> 복구 -> 실패 알림.
	void ConfirmAndRestore();

	// 페이지가 이력 화면으로 바꿀 때 포커스가 이전 화면에 있었으면 부른다(원본은 탭 막대로 간다).
	void FocusFirst();
	// Tab/Shift+Tab/Ctrl+Tab, 목록의 Ctrl+A/Ctrl+C, Esc/Alt+Left(콜백이 있을 때)를 소비한다.
	bool PreTranslateMessage(MSG* _pMessage);
	// 팔레트를 고정한다. 부르지 않으면 시스템 색을 따라간다.
	void SetPalette(const S_HISTORY_PALETTE& _Palette);
	// 시스템 색·테마가 바뀌면 최상위 창이 받은 통지를 전달한다.
	void OnThemeChanged();
	const S_HISTORY_PALETTE& Palette() const noexcept { return(m_Palette); }

	// 관측 자리.
	HWND TabHwnd() const noexcept { return(m_hTab); }
	HWND EventListHwnd() const noexcept { return(m_hEvents); }
	HWND RevisionListHwnd() const noexcept { return(m_hRevisions); }
	HWND RestoreButtonHwnd() const noexcept { return(m_hRestore); }
	HWND SelectionLabelHwnd() const noexcept { return(m_hSelection); }
	HWND RoleLabelHwnd() const noexcept { return(m_hRole); }
	HWND NoticeHwnd() const noexcept { return(m_hNotice); }
	HWND PreviewHwnd() const noexcept { return(m_hPreview); }
	HWND DiffHwnd() const noexcept { return(m_hDiff); }
	HWND PreviewPlaceholderHwnd() const noexcept { return(m_hPreviewHint); }
	HWND DiffPlaceholderHwnd() const noexcept { return(m_hDiffHint); }
	int ActiveTab() const noexcept;
	void SetActiveTab(int _nTab);

private:
	struct S_DIFF_WORKER;
	struct S_SPAN
	{
		LONG nStart{ 0 };
		LONG nEnd{ 0 };
		COLORREF nBack{ 0 };
		bool bHasText{ false };
		COLORREF nTextColor{ 0 };
	};
	// RichEdit 한 칸에 보이는 내용이다. 글꼴·팔레트가 바뀌면 이것으로 다시 그린다.
	struct S_RENDER
	{
		std::wstring sText;
		std::vector<S_SPAN> Spans;
	};

	static LRESULT CALLBACK WindowProcedure(HWND, UINT, WPARAM, LPARAM);
	static LRESULT CALLBACK ListSubclass(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
	LRESULT handle_message_(UINT, WPARAM, LPARAM);
	LRESULT on_notify_(const NMHDR* _pHeader);
	void layout_();
	void show_tab_();
	void apply_fonts_();
	void apply_colors_();
	void render_(HWND _hRich, const S_RENDER& _Content, HWND _hHint);
	void set_preview_(const std::string& _sUtf8);
	void clear_diff_();
	void set_diff_(S_RENDER _Content);
	void set_text_(HWND _hControl, const std::wstring& _sText);
	void request_diff_(const std::string& _sBefore, const std::string& _sAfter);
	void show_diff_(const pynote::core::domain::S_TEXT_DIFF& _Diff);
	void complete_diffs_();
	void stop_worker_();
	void apply_selection_();
	void flush_selection_();
	void event_selected_(int _nIndex);
	void set_restore_enabled_(bool _bEnabled);
	int widest_row_(HWND _hList) const;
	void update_columns_();
	std::wstring format_time_(std::int64_t _nEpochUs) const;
	std::wstring event_text_(const pynote::core::domain::S_EDIT_EVENT& _Event) const;
	std::wstring database_error_() const;

	HINSTANCE m_hInstance{ nullptr };
	HMODULE m_hRichModule{ nullptr };
	HWND m_hWnd{ nullptr };
	HWND m_hNotice{ nullptr };
	HWND m_hRole{ nullptr };
	HWND m_hTab{ nullptr };
	HWND m_hEvents{ nullptr };
	HWND m_hRevisions{ nullptr };
	HWND m_hSelection{ nullptr };
	HWND m_hRestore{ nullptr };
	HWND m_hPreview{ nullptr };
	HWND m_hDiff{ nullptr };
	HWND m_hPreviewHint{ nullptr };
	HWND m_hDiffHint{ nullptr };
	HFONT m_hFont{ nullptr };
	HBRUSH m_hWindowBrush{ nullptr };
	HBRUSH m_hBaseBrush{ nullptr };
	UINT m_nDpi{ 96 };
	int m_nEventsWidest{ 0 };		// 현재 글꼴로 잰 가장 긴 행 너비
	int m_nRevisionsWidest{ 0 };

	pynote::core::application::C_HISTORY_SERVICE* m_pService{ nullptr };
	pynote::core::storage::C_DATABASE* m_pDatabase{ nullptr };
	pynote::core::domain::C_TIME_ZONE_RESOLVER m_TimeZone;
	std::optional<std::string> m_sDocumentId{};
	std::optional<std::string> m_sCardId{};
	std::vector<pynote::core::domain::S_EDIT_EVENT> m_Events;
	std::vector<pynote::core::domain::S_CARD_REVISION> m_Revisions;
	S_RENDER m_Preview;
	S_RENDER m_Diff;
	S_HISTORY_PALETTE m_Palette{};
	bool m_bFollowSystemColors{ true };
	bool m_bNoticeVisible{ false };
	bool m_bSuppress{ false };
	bool m_bSelectionPending{ false };

	DiffFunction m_DiffFunction;
	std::size_t m_nAsyncBytes{ ASYNC_DIFF_BYTES };
	std::uint64_t m_nDiffGeneration{ 0 };
	std::optional<std::uint64_t> m_nPendingGeneration{};
	std::shared_ptr<S_DIFF_WORKER> m_pWorker;

	DestructivePreflight m_Preflight;
	RestoreConfirm m_Confirm;
	FailureNotice m_FailureNotice;
	CardRestored m_CardRestored;
	RestoreFailed m_RestoreFailed;
	BackRequest m_BackRequest;
};
