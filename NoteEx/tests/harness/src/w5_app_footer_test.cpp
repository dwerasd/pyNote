#include <catch_amalgamated.hpp>

#include "CCardList.h"
#include "CFindBar.h"
#include "CHistoryView.h"
#include "CTextEditor.h"
#include "pynote/harness/app_fixture.h"

#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/win32_harness.h"

#include <commctrl.h>
#include <ole2.h>
#include <shlobj.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// 편집면 아래 줄(상태 · 취소 · 저장)과 이탈·복구 질문의 원본 라벨이다. 원본은 ui/editor/card_editor.py
// 의 CardEditorWorkspace·_ask_close_choice·_ask_recovery_choice 다. 실입력은 만들지 않는다.

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::send_message;
	using pynote::harness::literals::operator""_s;

	// 단언 식은 narrow 문자열로 펼쳐지므로 CP949 밖 글자는 상수로 둔다.
	constexpr wchar_t SAVE_FAILED[] = L"저장 실패 — 다시 시도";
	constexpr wchar_t IME_REFUSED[] = L"저장 실패 — 한글 IME 조합을 확정한 뒤 다시 시도";

	std::wstring window_text(HWND _hWnd)
	{
		std::wstring sText(static_cast<std::size_t>(::GetWindowTextLengthW(_hWnd)) + 1, L'\0');
		sText.resize(static_cast<std::size_t>(::GetWindowTextW(_hWnd, sText.data(), static_cast<int>(sText.size()))));
		return(sText);
	}

	// 문서 하나와(_bCard) 열지 않은 카드 하나가 있는 앱 창이다.
	class C_FOOTER_WINDOW
	{
	public:
		explicit C_FOOTER_WINDOW(const std::vector<std::string>& _Bodies = {})
		{
			sDocumentId = App.CreateDocument(u8"아래 줄 문서"_s, 1);
			for (const std::string& sBody : _Bodies) { Cards.push_back(App.CreateCard(sDocumentId, sBody)); }
			App.WithDatabase([this](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
				{
					domain::S_WORKSPACE_WINDOW Saved;
					REQUIRE(_Repositories.SaveWorkspaceWindow("window-0", { sDocumentId }, sDocumentId,
						&Saved) == storage::E_REPO_RESULT::Ok);
				});
			App.Start();
		}

		C_MAIN& Window() { return(App.Window(0)); }
		C_DOCUMENT_PAGE& Page() { return(this->Window().DocumentPage()); }
		HWND Editor() { return(this->Page().EditorHwnd()); }
		HWND EditorPane() { return(::GetParent(this->Editor())); }
		HWND Label() { return(this->Page().StatusLabelHwnd()); }
		HWND Cancel() { return(this->Page().CancelButtonHwnd()); }
		HWND Save() { return(this->Page().SaveButtonHwnd()); }
		std::wstring Status() { return(window_text(this->Label())); }
		bool Enabled() { return(::IsWindowEnabled(this->Save()) != FALSE && ::IsWindowEnabled(this->Cancel()) != FALSE); }
		bool Disabled() { return(::IsWindowEnabled(this->Save()) == FALSE && ::IsWindowEnabled(this->Cancel()) == FALSE); }

		void Click(HWND _hButton)
		{
			send_message(_hButton, BM_CLICK, 0, 0);
			C_APP_FIXTURE::Pump();
		}

		void Type(const std::wstring& _sText) { C_APP_FIXTURE::Type(this->Window(), _sText); }

		std::vector<domain::S_CARD> Stored()
		{
			std::vector<domain::S_CARD> Result;
			REQUIRE(App.App().Repositories().ListCards(sDocumentId, &Result) == storage::E_REPO_RESULT::Ok);
			return(Result);
		}

		C_APP_FIXTURE App;
		std::string sDocumentId;
		std::vector<std::string> Cards;
	};

	RECT in_pane(HWND _hPane, HWND _hChild)
	{
		RECT Rect{};
		::GetWindowRect(_hChild, &Rect);
		::MapWindowPoints(nullptr, _hPane, reinterpret_cast<POINT*>(&Rect), 2);
		return(Rect);
	}

	bool text_fits(HWND _hButton)
	{
		RECT Client{};
		::GetClientRect(_hButton, &Client);
		const std::wstring sText = window_text(_hButton);
		const HDC hDc = ::GetDC(_hButton);
		const HGDIOBJ hOld = ::SelectObject(hDc, reinterpret_cast<HFONT>(::SendMessageW(_hButton, WM_GETFONT, 0, 0)));
		SIZE Size{};
		::GetTextExtentPoint32W(hDc, sText.c_str(), static_cast<int>(sText.size()), &Size);
		::SelectObject(hDc, hOld);
		::ReleaseDC(_hButton, hDc);
		return(Size.cx <= Client.right);
	}

	std::wstring tooltip_of(C_FOOTER_WINDOW& _Window, HWND _hButton)
	{
		wchar_t Text[256]{};
		TTTOOLINFOW Info{};
		Info.cbSize = TTTOOLINFOW_V1_SIZE;
		Info.hwnd = ::GetParent(_Window.Page().CardListHwnd());
		Info.uId = reinterpret_cast<UINT_PTR>(_hButton);
		Info.lpszText = Text;
		send_message(_Window.Page().TooltipHwnd(), TTM_GETTEXTW, ARRAYSIZE(Text), reinterpret_cast<LPARAM>(&Info));
		return(Text);
	}

	// ---- 질문 상자 ----
	struct S_BOX_SEEN
	{
		int nSeen{ 0 };
		std::wstring sTitle;
		std::wstring sBody;
		std::vector<std::wstring> Buttons;
		LRESULT nDefault{ 0 };
		bool bFits{ true };
		int nTicks{ 0 };
		WORD nAnswer{ IDCANCEL };
	};
	S_BOX_SEEN g_Seen;

	BOOL CALLBACK read_box(HWND _hWnd, LPARAM)
	{
		wchar_t szClass[16]{};
		::GetClassNameW(_hWnd, szClass, ARRAYSIZE(szClass));
		if (std::wcscmp(szClass, L"#32770") != 0 || !::IsWindowVisible(_hWnd) || !::GetDlgItem(_hWnd, IDYES))
		{
			return(TRUE);
		}
		++g_Seen.nSeen;
		g_Seen.sTitle = window_text(_hWnd);
		g_Seen.sBody = window_text(::GetDlgItem(_hWnd, 0xFFFF));
		g_Seen.nDefault = ::SendMessageW(_hWnd, DM_GETDEFID, 0, 0);
		for (const int nId : { IDYES, IDNO, IDCANCEL })
		{
			g_Seen.Buttons.push_back(window_text(::GetDlgItem(_hWnd, nId)));
			g_Seen.bFits = g_Seen.bFits && text_fits(::GetDlgItem(_hWnd, nId));
		}
		::PostMessageW(_hWnd, WM_COMMAND, g_Seen.nAnswer, 0);
		return(FALSE);
	}

	void CALLBACK box_tick(HWND, UINT, UINT_PTR _nId, DWORD)
	{
		::EnumThreadWindows(::GetCurrentThreadId(), &read_box, 0);
		if (g_Seen.nSeen > 0 || ++g_Seen.nTicks > 100) { ::KillTimer(nullptr, _nId); }
	}

	void arm_box(WORD _nAnswer)
	{
		g_Seen = S_BOX_SEEN{};
		g_Seen.nAnswer = _nAnswer;
		::SetTimer(nullptr, 0, 50, &box_tick);
	}

	// CF_HDROP 만 내놓는 데이터 객체(스택 객체).
	class C_FILE_DATA final : public IDataObject
	{
	public:
		explicit C_FILE_DATA(const std::filesystem::path& _Path) : m_sList(_Path.wstring())
		{
			m_sList.push_back(L'\0');
			m_sList.push_back(L'\0');
		}
		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID _Iid, void** _ppOut) override
		{
			if (_Iid != IID_IUnknown && _Iid != IID_IDataObject) { *_ppOut = nullptr; return(E_NOINTERFACE); }
			*_ppOut = this;
			return(S_OK);
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return(2); }
		ULONG STDMETHODCALLTYPE Release() override { return(1); }
		HRESULT STDMETHODCALLTYPE GetData(FORMATETC* _pFormat, STGMEDIUM* _pMedium) override
		{
			if (this->QueryGetData(_pFormat) != S_OK) { return(DV_E_FORMATETC); }
			const std::size_t nBytes = sizeof(DROPFILES) + m_sList.size() * sizeof(wchar_t);
			const HGLOBAL hData = ::GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, nBytes);
			if (!hData) { return(E_OUTOFMEMORY); }
			auto* pDrop = static_cast<DROPFILES*>(::GlobalLock(hData));
			pDrop->pFiles = sizeof(DROPFILES);
			pDrop->fWide = TRUE;
			std::memcpy(reinterpret_cast<BYTE*>(pDrop) + sizeof(DROPFILES), m_sList.data(), m_sList.size() * sizeof(wchar_t));
			::GlobalUnlock(hData);
			_pMedium->tymed = TYMED_HGLOBAL;
			_pMedium->hGlobal = hData;
			_pMedium->pUnkForRelease = nullptr;
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* _pFormat) override
		{
			return(_pFormat->cfFormat == CF_HDROP && (_pFormat->tymed & TYMED_HGLOBAL) != 0 ? S_OK : DV_E_FORMATETC);
		}
		HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return(E_NOTIMPL); }
		HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC*) override { return(E_NOTIMPL); }
		HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return(E_NOTIMPL); }
		HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD, IEnumFORMATETC**) override { return(E_NOTIMPL); }
		HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return(E_NOTIMPL); }
		HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return(E_NOTIMPL); }
		HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return(E_NOTIMPL); }

	private:
		std::wstring m_sList;
	};

	// 확정 카드를 연 뒤 조합 글자만 띄운다(초안은 깨끗하다).
	void start_clean_preedit(C_FOOTER_WINDOW& _Window)
	{
		auto pScript = std::make_shared<std::wstring>(L"ㅎ");
		_Window.Page().Editor().SetImeReader([pScript](HWND, LPARAM _lParam, auto* _pSnapshot) -> bool
			{
				if ((_lParam & GCS_COMPSTR) != 0) { _pSnapshot->sComposition = *pScript; }
				if ((_lParam & GCS_CURSORPOS) != 0) { _pSnapshot->nCompositionCursor = 1; }
				return(true);
			});
		send_message(_Window.Editor(), WM_IME_STARTCOMPOSITION, 0, 0);
		send_message(_Window.Editor(), WM_IME_COMPOSITION, 0, GCS_COMPSTR | GCS_CURSORPOS);
		REQUIRE(_Window.Page().Editor().IsComposing());
	}
}

// 대응 원본 없음. 아래 줄의 배치·글꼴은 원본이 Qt 배치로 정하던 것이라 pytest node ID 는 존재하지 않는다.
TEST_CASE("W5 app footer row sits under the editor with the find bar font", "[W5-footer]")
{
	C_FOOTER_WINDOW W({ "A" });
	const HWND hPane = W.EditorPane();
	for (const HWND hControl : { W.Label(), W.Cancel(), W.Save() })
	{
		REQUIRE(::GetParent(hControl) == hPane);
		CHECK(::IsWindowVisible(hControl) != FALSE);
	}
	RECT Pane{};
	::GetClientRect(hPane, &Pane);
	const RECT Label = in_pane(hPane, W.Label());
	const RECT Cancel = in_pane(hPane, W.Cancel());
	const RECT Save = in_pane(hPane, W.Save());
	const RECT Editor = in_pane(hPane, W.Editor());
	CHECK(Editor.bottom <= Label.top);
	CHECK(Label.left == 0);
	CHECK(Label.right <= Cancel.left);
	CHECK(Cancel.right < Save.left);
	CHECK(Save.right == Pane.right);
	CHECK(Save.bottom == Pane.bottom);
	CHECK(Cancel.top == Save.top);
	CHECK(window_text(W.Cancel()) == L"취소");
	CHECK(window_text(W.Save()) == L"저장 Ctrl+S");
	CHECK(text_fits(W.Cancel()));
	CHECK(text_fits(W.Save()));
	const HWND hBar = ::GetParent(W.Page().FindHwnd());
	CHECK(::SendMessageW(W.Save(), WM_GETFONT, 0, 0) == ::SendMessageW(W.Page().FindHwnd(), WM_GETFONT, 0, 0));
	CHECK(::SendMessageW(W.Label(), WM_GETFONT, 0, 0) == ::SendMessageW(W.Save(), WM_GETFONT, 0, 0));
	// 찾기 막대가 열려도 아래 줄은 그대로고 편집면만 줄어든다.
	W.Page().ShowFind(false);
	CHECK(in_pane(hPane, W.Save()).top == Save.top);
	CHECK(in_pane(hPane, W.Editor()).top >= in_pane(hPane, hBar).bottom);
	CHECK(in_pane(hPane, W.Editor()).bottom <= Save.top);
	// 문서를 바꿔 페이지를 다시 세워도 아래 줄은 한 벌이다.
	const std::string sOther = W.App.CreateDocument(u8"다른 문서"_s, 2);
	REQUIRE(W.Window().OpenDocumentLocal(sOther));
	int nStatics = 0;
	for (HWND hChild = ::GetWindow(hPane, GW_CHILD); hChild; hChild = ::GetWindow(hChild, GW_HWNDNEXT))
	{
		wchar_t szClass[32]{};
		::GetClassNameW(hChild, szClass, ARRAYSIZE(szClass));
		if (::_wcsicmp(szClass, L"Static") == 0) { ++nStatics; }
	}
	CHECK(nStatics == 1);
	CHECK(W.Status() == L"새 카드를 입력하세요.");
}

// 대응 원본: tests/ui/test_card_editor.py::test_workspace_keeps_one_editable_surface_without_input_stack
TEST_CASE("PLAN-W5-0005 the workspace keeps one editable surface and its buttons follow the card", "[W5-footer][PLAN-W5-0005]")
{
	C_FOOTER_WINDOW W({ "A" });
	const HWND hEditor = W.Editor();
	const HWND hList = W.Page().CardListHwnd();
	CHECK(::IsWindowVisible(hEditor) != FALSE);
	CHECK(::IsWindowVisible(hList) != FALSE);
	CHECK(W.Disabled());

	REQUIRE(W.Window().OpenCard(W.Cards[0]));
	CHECK(W.Page().EditorCardId() == std::optional<std::string>(W.Cards[0]));
	CHECK(W.Editor() == hEditor);
	CHECK(::IsWindowVisible(hEditor) != FALSE);
	CHECK(::IsWindowVisible(hList) != FALSE);
	CHECK(W.Enabled());

	REQUIRE(::SetWindowPos(W.Window().m_hWnd, nullptr, 0, 0, 1000, 500, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE);
	C_APP_FIXTURE::Pump();
	CHECK(::IsWindowVisible(hEditor) != FALSE);

	W.Click(W.Cancel());
	CHECK_FALSE(W.Page().HasSession());
	CHECK(::IsWindowVisible(hEditor) != FALSE);
	CHECK(::IsWindowVisible(hList) != FALSE);
	CHECK(W.Disabled());
}

// 대응 원본: tests/ui/test_card_editor.py::test_workspace_save_and_cancel_buttons_have_korean_tooltips
TEST_CASE("PLAN-W5-0008 save and cancel buttons carry the Korean tooltips", "[W5-footer][PLAN-W5-0008]")
{
	C_FOOTER_WINDOW W;
	CHECK(tooltip_of(W, W.Save()) == L"초안을 카드에 확정하고 새 리비전을 만든다");
	CHECK(tooltip_of(W, W.Cancel()) ==
		L"편집기를 닫으며 변경을 자동 저장한다. 저장 실패 시에만 저장/버리기/계속 편집을 묻는다");
}

// 대응 원본 없음. 저장 단추·상태 문안의 주 경로(원본 save_current·_sync_session·show_notice)다.
TEST_CASE("W5 app save button commits like the save command and the status follows", "[W5-footer][WTL-CAP-FI-084][WTL-CAP-FI-085]")
{
	C_FOOTER_WINDOW W({ "A" });
	REQUIRE(W.Window().OpenCard(W.Cards[0]));
	CHECK(W.Status() == L"저장됨");
	W.Page().ShowNotice(L"안내 문안");
	CHECK(W.Status() == L"안내 문안");
	send_message(W.Editor(), EM_SETSEL, static_cast<WPARAM>(-1), -1);
	W.Type(L"B");
	CHECK(W.Status() == L"편집 중");
	const std::size_t nRevisions = W.App.RevisionCount(W.Cards[0]);

	W.Click(W.Save());

	CHECK(W.App.Card(W.Cards[0]).sBody == "AB");
	CHECK(W.App.RevisionCount(W.Cards[0]) == nRevisions + 1);
	CHECK(W.Page().HasSession());
	CHECK(W.Enabled());
	CHECK(W.Status().starts_with(L"저장됨 "));
	CHECK(W.Status().size() == std::wstring(L"저장됨 00:00:00").size());
	// 창 상태 바는 그대로다.
	CHECK(C_APP_FIXTURE::StatusText(W.Window()).find(L"모든 변경 저장됨") != std::wstring::npos);

	W.Type(L"C");
	CHECK(W.Status() == L"편집 중");
	REQUIRE(W.Page().Protect());
	C_APP_FIXTURE::Pump();
	CHECK(W.Status().starts_with(L"초안 보호됨 "));

	W.App.Execute("CREATE TRIGGER deny_save BEFORE UPDATE OF body ON cards "
		"BEGIN SELECT RAISE(ABORT, 'injected save'); END");
	W.Click(W.Save());
	CHECK(W.Status() == SAVE_FAILED);
	CHECK(W.App.Card(W.Cards[0]).sBody == "AB");
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_single_surface_structure_and_state_contract
TEST_CASE("PLAN-W5-0060 single surface structure and state contract", "[W5-footer][PLAN-W5-0060]")
{
	C_FOOTER_WINDOW W;
	int nSurfaces = 0;
	::EnumChildWindows(W.EditorPane(), [](HWND _hChild, LPARAM _lParam) -> BOOL
		{
			wchar_t szClass[64]{};
			::GetClassNameW(_hChild, szClass, ARRAYSIZE(szClass));
			if (std::wcscmp(szClass, L"NoteExEditor") == 0) { ++*reinterpret_cast<int*>(_lParam); }
			return(TRUE);
		}, reinterpret_cast<LPARAM>(&nSurfaces));
	CHECK(nSurfaces == 1);
	CHECK_FALSE(W.Page().EditorCardId().has_value());
	CHECK(W.Disabled());
	CHECK(W.Status() == L"새 카드를 입력하세요.");
	CHECK(::IsWindowVisible(W.EditorPane()) != FALSE);
	::InvalidateRect(W.Editor(), nullptr, FALSE);
	::UpdateWindow(W.Editor());
	CHECK(W.Page().Editor().LastFrame().bPlaceholderDrawn);

	W.Type(L"x");

	CHECK(W.Page().EditorCardId().has_value());
	CHECK(W.Enabled());
	CHECK(W.Status() == L"저장됨");
	CHECK(::IsWindowVisible(W.EditorPane()) != FALSE);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_reopening_connected_card_has_bounded_signal_side_effects
TEST_CASE("PLAN-W5-0061 reopening the connected card has bounded side effects", "[W5-footer][PLAN-W5-0061]")
{
	C_FOOTER_WINDOW W;
	REQUIRE(W.Page().Editor().InsertText(L"이미 연결된 카드", E_TEXT_INPUT_SOURCE::Paste));
	const auto sCardId = W.Page().EditorCardId();
	REQUIRE(sCardId.has_value());
	REQUIRE(W.Page().CardList().Projection()->CurrentCardId() == sCardId);
	const std::size_t nRevisions = W.App.RevisionCount(*sCardId);
	const int nScroll = W.Page().CardList().ScrollOffsetDip();
	std::vector<std::string> Revealed;
	int nChanges = 0;
	W.Page().SetRevealObserver([&Revealed](const std::string& _sId) { Revealed.push_back(_sId); });
	W.Page().SetChangeNotifier([&nChanges]() { ++nChanges; });

	::SetFocus(W.Page().CardListHwnd());
	send_message(W.Page().CardListHwnd(), WM_KEYDOWN, VK_RETURN, 1);
	C_APP_FIXTURE::Pump();

	CHECK(W.Page().EditorCardId() == sCardId);
	CHECK(::GetFocus() == W.Editor());
	CHECK(Revealed == std::vector<std::string>{ *sCardId });
	CHECK(nChanges == 0);
	CHECK(W.App.RevisionCount(*sCardId) == nRevisions);
	CHECK(W.Page().CardList().Projection()->CurrentCardId() == sCardId);
	CHECK(W.Page().CardList().ScrollOffsetDip() == nScroll);
	CHECK(W.Status() == L"저장됨");
	CHECK(W.Enabled());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_connected_close_paths_focus_editor (cancel)
TEST_CASE("PLAN-W5-0039 connected cancel close focuses the editor", "[W5-footer][PLAN-W5-0039]")
{
	C_FOOTER_WINDOW W;
	REQUIRE(W.Page().Editor().InsertText(L"cancel", E_TEXT_INPUT_SOURCE::Paste));
	REQUIRE(W.Page().HasSession());
	::SetFocus(W.Editor());

	W.Click(W.Cancel());

	CHECK(::GetFocus() == W.Editor());
	CHECK_FALSE(W.Page().HasSession());
	CHECK(W.Disabled());
	CHECK(W.Status() == L"새 카드를 입력하세요.");
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_surface_close_gestures_keep_editor_focus (cancel)
TEST_CASE("PLAN-W5-0046 empty surface cancel keeps the editor focus", "[W5-footer][PLAN-W5-0046]")
{
	C_FOOTER_WINDOW W;
	::SetFocus(W.Editor());
	REQUIRE(W.Disabled());

	W.Click(W.Cancel());

	CHECK(::GetFocus() == W.Editor());
	CHECK_FALSE(W.Page().HasSession());
	CHECK(W.Stored().empty());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_clean_connected_preedit_blocks_every_leave_entrypoint (cancel)
TEST_CASE("PLAN-W5-0052 clean connected preedit blocks the cancel leave", "[W5-footer][PLAN-W5-0052]")
{
	C_FOOTER_WINDOW W({ "clean IME" });
	REQUIRE(W.Window().OpenCard(W.Cards[0]));
	const std::size_t nRevisions = W.App.RevisionCount(W.Cards[0]);
	start_clean_preedit(W);
	REQUIRE_FALSE(W.Page().HasDirtySession());

	// 원본 cancel_button.click() 처럼 포커스를 옮기지 않고 단추 통지만 보낸다.
	send_message(W.EditorPane(), WM_COMMAND, MAKEWPARAM(IDC_DOCUMENT_CANCEL, BN_CLICKED),
		reinterpret_cast<LPARAM>(W.Cancel()));
	C_APP_FIXTURE::Pump();

	CHECK(W.Page().EditorCardId() == std::optional<std::string>(W.Cards[0]));
	CHECK(W.Page().Editor().IsComposing());
	CHECK(W.App.RevisionCount(W.Cards[0]) == nRevisions);
	CHECK(W.App.nLeaveAsks == 0);
	CHECK(W.App.Messages.empty());
	CHECK(W.Status() == IME_REFUSED);
	send_message(W.Editor(), WM_IME_COMPOSITION, 0, 0);
	send_message(W.Editor(), WM_IME_ENDCOMPOSITION, 0, 0);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_surface_save_never_calls_coordinator (button)
TEST_CASE("PLAN-W6-0114 empty surface save button never saves", "[W5-footer][PLAN-W6-0114]")
{
	C_FOOTER_WINDOW W;
	CHECK(W.Disabled());

	W.Click(W.Save());

	CHECK(W.Stored().empty());
	CHECK(W.App.Drafts(W.sDocumentId).empty());
	CHECK_FALSE(W.Page().HasSession());
	CHECK(W.Status() == L"새 카드를 입력하세요.");
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_hidden_row_import_still_refreshes_history
TEST_CASE("PLAN-W7-0027 hidden row import still refreshes history", "[W5-footer][PLAN-W7-0027]")
{
	C_FOOTER_WINDOW W;
	std::vector<std::wstring> Errors;
	W.Page().SetDropErrorReporter([&Errors](HWND, const std::wstring&, const std::wstring& _sText) { Errors.push_back(_sText); });
	W.Page().SetSourceFilter(domain::E_CARD_SOURCE::Typing);
	REQUIRE(W.Page().CardList().Projection()->RowCount() == 0);
	const HWND hRevisions = W.Page().History().RevisionListHwnd();
	REQUIRE(ListView_GetItemCount(hRevisions) == 0);
	const std::filesystem::path Path = W.App.Root() / L"hidden-import.txt";
	{
		std::ofstream Stream(Path, std::ios::binary);
		const std::string sBody = u8"필터에 숨은 카드"_s;
		Stream.write(sBody.data(), static_cast<std::streamsize>(sBody.size()));
		REQUIRE(Stream.good());
	}

	C_FILE_DATA Data(Path);
	IDropTarget* pTarget = W.Page().Editor().DropTargetForTest();
	REQUIRE(pTarget != nullptr);
	POINT Screen{ 20, 20 };
	::ClientToScreen(W.Editor(), &Screen);
	const POINTL Where{ Screen.x, Screen.y };
	DWORD nEffect = DROPEFFECT_COPY;
	REQUIRE(pTarget->DragEnter(&Data, MK_LBUTTON, Where, &nEffect) == S_OK);
	REQUIRE(pTarget->Drop(&Data, MK_LBUTTON, Where, &nEffect) == S_OK);
	C_APP_FIXTURE::Pump();

	const auto Stored = W.Stored();
	REQUIRE(Stored.size() == 1);
	CHECK(Stored.front().eSource == domain::E_CARD_SOURCE::Import);
	CHECK(W.Page().CardList().Projection()->RowCount() == 0);
	CHECK(W.Page().EditorCardId() == std::optional<std::string>(Stored.front().sId));
	CHECK(ListView_GetItemCount(hRevisions) == 1);
	CHECK(Errors.empty());
	CHECK(W.Enabled());
}

// 대응 원본 없음. 원본 QMessageBox 의 addButton 라벨이며 문안 확인용 pytest node ID 는 존재하지 않는다.
TEST_CASE("W5 app leave and recovery boxes carry the original button labels", "[W5-footer]")
{
	const S_APPLICATION_SERVICES Services = ProductionServices();
	pynote::harness::TestWindow Owner(pynote::harness::TestWindowOptions{ L"소유 창", 320, 200, true });

	arm_box(IDNO);
	CHECK(Services.AskLeave(Owner.hwnd()) == C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Discard);
	CHECK(g_Seen.nSeen == 1);
	CHECK(g_Seen.sTitle == L"미저장 초안");
	CHECK(g_Seen.sBody == L"저장하지 않은 변경이 있습니다.");
	CHECK(g_Seen.Buttons == std::vector<std::wstring>{ L"저장", L"버리기", L"계속 편집" });
	CHECK(LOWORD(g_Seen.nDefault) == IDYES);
	CHECK(g_Seen.bFits);

	app::S_DRAFT_RECOVERY_CANDIDATE Candidate;
	Candidate.sCommittedText = "committed";
	Candidate.Draft.sDraftText = "draft";
	arm_box(IDCANCEL);
	CHECK(Services.AskRecovery(Owner.hwnd(), Candidate, C_DOCUMENT_PAGE::E_RECOVERY_CONTEXT::Startup) ==
		app::E_DRAFT_DISPOSITION::Later);
	CHECK(g_Seen.nSeen == 1);
	CHECK(g_Seen.sTitle == L"미저장 초안 발견");
	CHECK(g_Seen.Buttons == std::vector<std::wstring>{ L"복구", L"버리기", L"나중에" });
	CHECK(LOWORD(g_Seen.nDefault) == IDYES);
	CHECK(g_Seen.bFits);
	CHECK(g_Seen.sBody.find(L"예:") == std::wstring::npos);
	CHECK(g_Seen.sBody.find(L"[recovery draft]") != std::wstring::npos);
}
