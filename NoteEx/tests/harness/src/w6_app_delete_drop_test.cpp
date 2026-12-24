// W6 [W6-delete-drop] - 카드 삭제(메뉴·끌어 삭제 영역)·파일 드롭·뒤로 이동 행을 실제
// CApplication + C_MAIN 위에서 본다. 원본은 tests/ui/test_card_context_menu.py·test_card_drag.py·
// test_editor_file_drop.py·test_editor_split_and_last_tab.py 다.
// 실입력과 모달 끌기 루프는 만들지 않는다 - 자기 시험 창에 메시지를 보내고 드롭 대상 인터페이스를 부른다.
#include <catch_amalgamated.hpp>

#include "CCardList.h"
#include "CTextEditor.h"
#include "pynote/harness/app_fixture.h"

#include "Resource.h"
#include "pynote/core/application/draft_coordinator.h"
#include "pynote/core/application/save_coordinator.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/win32_harness.h"

#include <ole2.h>
#include <shlobj.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::send_message;
	using pynote::harness::literals::operator""_s;
	using E_LEAVE = C_DOCUMENT_PAGE::E_LEAVE_CHOICE;
	using E_DELETE = C_DOCUMENT_PAGE::E_DRAG_DELETE_CHOICE;

	using Errors_t = std::vector<std::pair<std::wstring, std::wstring>>;

	std::string utf8_of(const std::wstring& _sText)
	{
		const int nSize = ::WideCharToMultiByte(CP_UTF8, 0, _sText.data(),
			static_cast<int>(_sText.size()), nullptr, 0, nullptr, nullptr);
		std::string Result(static_cast<std::size_t>(nSize), '\0');
		::WideCharToMultiByte(CP_UTF8, 0, _sText.data(), static_cast<int>(_sText.size()),
			Result.data(), nSize, nullptr, nullptr);
		return(Result);
	}

	// 앱 창 하나가 문서 하나를 연 상태다. 드롭·삭제 알림은 Errors 에 모은다.
	class C_WINDOW
	{
	public:
		explicit C_WINDOW(const std::vector<std::wstring>& _Bodies = {})
		{
			sDocumentId = App.CreateDocument(u8"삭제 문서"_s, 1);
			for (const std::wstring& sBody : _Bodies)
			{
				Cards.push_back(App.CreateCard(sDocumentId, utf8_of(sBody)));
			}
			App.WithDatabase([this](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
				{
					domain::S_WORKSPACE_WINDOW Saved;
					REQUIRE(_Repositories.SaveWorkspaceWindow("window-0", { sDocumentId }, sDocumentId,
						&Saved) == storage::E_REPO_RESULT::Ok);
				});
			App.Start();
			this->Page().SetDropErrorReporter(
				[this](HWND, const std::wstring& _sTitle, const std::wstring& _sText)
				{
					Errors.emplace_back(_sTitle, _sText);
				});
		}

		C_MAIN& Window() { return(App.Window(0)); }
		C_DOCUMENT_PAGE& Page() { return(this->Window().DocumentPage()); }
		C_CARD_LIST& List() { return(this->Page().CardList()); }
		HWND Editor() { return(this->Page().EditorHwnd()); }

		std::wstring Text()
		{
			std::wstring sText(static_cast<std::size_t>(::GetWindowTextLengthW(this->Editor())) + 1, L'\0');
			sText.resize(static_cast<std::size_t>(::GetWindowTextW(this->Editor(), sText.data(),
				static_cast<int>(sText.size()))));
			return(sText);
		}

		void Type(const std::wstring& _sText) { C_APP_FIXTURE::Type(this->Window(), _sText); }

		// 원본 setPlainText 자리 - 전부 고른 뒤 친다.
		void Replace(const std::wstring& _sText)
		{
			send_message(this->Editor(), EM_SETSEL, 0, -1);
			this->Type(_sText);
		}

		void Command(int _nCommand)
		{
			send_message(this->Window().m_hWnd, WM_COMMAND, MAKEWPARAM(_nCommand, 0), 0);
			C_APP_FIXTURE::Pump();
		}

		std::vector<domain::S_CARD> StoredCards()
		{
			std::vector<domain::S_CARD> Result;
			REQUIRE(App.App().Repositories().ListCards(sDocumentId, &Result) == storage::E_REPO_RESULT::Ok);
			return(Result);
		}

		bool Deleted(const std::string& _sCardId) { return(App.Card(_sCardId).nDeletedAtUs.has_value()); }

		std::vector<app::S_DRAFT_RECOVERY_CANDIDATE> Candidates()
		{
			const auto Result = App.App().DraftCoordinator().RecoveryCandidates(sDocumentId);
			REQUIRE(Result.eOutcome == app::E_DRAFT_OUTCOME::Ok);
			return(Result.Candidates);
		}

		POINT RowPoint(const std::string& _sCardId)
		{
			const auto nRow = this->List().Projection()->RowForCard(_sCardId);
			REQUIRE(nRow);
			const S_DIP_RECT Row = this->List().RowRectDip(*nRow);
			return(this->Pixels(Row.nLeft + Row.nWidth / 2, Row.nTop + Row.nHeight / 2));
		}

		POINT ZonePoint()
		{
			const S_DIP_RECT Zone = this->List().DeleteZoneRectDip();
			return(this->Pixels(Zone.nLeft + Zone.nWidth / 2, Zone.nTop + Zone.nHeight / 2));
		}

		// 원본 _gesture: 행 누름 -> 임계를 넘는 이동 -> 놓기. 끌기 실행기는 이동 안에서 불린다.
		void Gesture(const std::string& _sCardId)
		{
			const HWND hList = this->Page().CardListHwnd();
			const POINT From = this->RowPoint(_sCardId);
			const POINT To{ From.x + CARD_DRAG_DISTANCE_DIP * 4, From.y };
			send_message(hList, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(From.x, From.y));
			send_message(hList, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(To.x, To.y));
			send_message(hList, WM_LBUTTONUP, 0, MAKELPARAM(To.x, To.y));
			C_APP_FIXTURE::Pump();
		}

		// 카드를 삭제 영역에 놓는다. _Before 는 누름과 놓기 사이에 일어나는 일이다.
		void DragDelete(const std::string& _sCardId, const std::function<void()>& _Before = {})
		{
			int nDrags = 0;
			this->List().SetDragRunner([&](IDataObject* _pData, IDropSource*, DWORD, DWORD* _pEffect) -> HRESULT
				{
					++nDrags;
					if (_Before) { _Before(); }
					POINT Screen = this->ZonePoint();
					::ClientToScreen(this->Page().CardListHwnd(), &Screen);
					const POINTL Where{ Screen.x, Screen.y };
					IDropTarget* pTarget = this->List().DropTargetForTest();
					DWORD nEffect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
					REQUIRE(pTarget->DragEnter(_pData, MK_LBUTTON, Where, &nEffect) == S_OK);
					REQUIRE(nEffect == DROPEFFECT_MOVE);
					nEffect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
					REQUIRE(pTarget->Drop(_pData, MK_LBUTTON, Where, &nEffect) == S_OK);
					*_pEffect = DROPEFFECT_MOVE;
					return(DRAGDROP_S_DROP);
				});
			this->Gesture(_sCardId);
			REQUIRE(nDrags == 1);
		}

		void DenySave()
		{
			App.Execute("CREATE TRIGGER deny_save BEFORE UPDATE OF body ON cards "
				"BEGIN SELECT RAISE(ABORT, 'injected save'); END");
		}

		C_APP_FIXTURE App;
		std::string sDocumentId;
		std::vector<std::string> Cards;
		Errors_t Errors;

	private:
		POINT Pixels(int _nXDip, int _nYDip)
		{
			const int nDpi = static_cast<int>(::GetDpiForWindow(this->Page().CardListHwnd()));
			return(POINT{ ::MulDiv(_nXDip, nDpi, USER_DEFAULT_SCREEN_DPI),
				::MulDiv(_nYDip, nDpi, USER_DEFAULT_SCREEN_DPI) });
		}
	};

	// 삭제 질문 상자(진짜 모달)를 타이머로 읽고 취소를 누른다.
	struct S_BOX_SEEN
	{
		int nSeen{ 0 };
		std::wstring sTitle;
		std::vector<std::wstring> Buttons;
		bool bLabelsFit{ true };
		int nTicks{ 0 };
	};
	S_BOX_SEEN g_Box;

	BOOL CALLBACK read_message_box(HWND _hWnd, LPARAM)
	{
		wchar_t szClass[16]{};
		::GetClassNameW(_hWnd, szClass, ARRAYSIZE(szClass));
		if (std::wcscmp(szClass, L"#32770") != 0 || !::IsWindowVisible(_hWnd)) { return(TRUE); }
		if (::GetDlgItem(_hWnd, IDYES))
		{
			++g_Box.nSeen;
			wchar_t szText[64]{};
			::GetWindowTextW(_hWnd, szText, ARRAYSIZE(szText));
			g_Box.sTitle = szText;
			for (const int nId : { IDYES, IDNO, IDCANCEL })
			{
				const HWND hButton = ::GetDlgItem(_hWnd, nId);
				::GetWindowTextW(hButton, szText, ARRAYSIZE(szText));
				g_Box.Buttons.emplace_back(szText);
				RECT Client{};
				::GetClientRect(hButton, &Client);
				const HDC hDc = ::GetDC(hButton);
				const HGDIOBJ hOld = ::SelectObject(hDc,
					reinterpret_cast<HFONT>(::SendMessageW(hButton, WM_GETFONT, 0, 0)));
				SIZE Size{};
				::GetTextExtentPoint32W(hDc, szText, static_cast<int>(std::wcslen(szText)), &Size);
				::SelectObject(hDc, hOld);
				::ReleaseDC(hButton, hDc);
				if (Size.cx > Client.right) { g_Box.bLabelsFit = false; }
			}
			::PostMessageW(_hWnd, WM_COMMAND, IDCANCEL, 0);
		}
		// 다른 모양의 상자가 떠도 시험이 멈추지 않게 닫는다.
		else { ::PostMessageW(_hWnd, WM_CLOSE, 0, 0); }
		return(FALSE);
	}

	void CALLBACK box_timer(HWND, UINT, UINT_PTR _nId, DWORD)
	{
		::EnumThreadWindows(::GetCurrentThreadId(), &read_message_box, 0);
		if (g_Box.nSeen > 0 || ++g_Box.nTicks > 100) { ::KillTimer(nullptr, _nId); }
	}

	// CF_HDROP 만 내놓는 데이터 객체(스택 객체).
	class C_FILES final : public IDataObject
	{
	public:
		explicit C_FILES(const std::vector<std::filesystem::path>& _Paths)
		{
			for (const auto& Path : _Paths)
			{
				m_sList += Path.wstring();
				m_sList.push_back(L'\0');
			}
			m_sList.push_back(L'\0');
		}
		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID _Riid, void** _ppObject) override
		{
			if (_Riid != IID_IUnknown && _Riid != IID_IDataObject) { *_ppObject = nullptr; return(E_NOINTERFACE); }
			*_ppObject = static_cast<IDataObject*>(this);
			return(S_OK);
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return(1); }
		ULONG STDMETHODCALLTYPE Release() override { return(1); }
		HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* _pFormat) override
		{
			return(_pFormat->cfFormat == CF_HDROP ? S_OK : DV_E_FORMATETC);
		}
		HRESULT STDMETHODCALLTYPE GetData(FORMATETC* _pFormat, STGMEDIUM* _pMedium) override
		{
			if (_pFormat->cfFormat != CF_HDROP) { return(DV_E_FORMATETC); }
			const std::size_t nNames = m_sList.size() * sizeof(wchar_t);
			const HGLOBAL hMemory = ::GlobalAlloc(GMEM_MOVEABLE, sizeof(DROPFILES) + nNames);
			BYTE* pBytes = static_cast<BYTE*>(::GlobalLock(hMemory));
			DROPFILES Header{};
			Header.pFiles = sizeof(DROPFILES);
			Header.fWide = TRUE;
			std::memcpy(pBytes, &Header, sizeof(Header));
			std::memcpy(pBytes + sizeof(Header), m_sList.data(), nNames);
			::GlobalUnlock(hMemory);
			*_pMedium = STGMEDIUM{};
			_pMedium->tymed = TYMED_HGLOBAL;
			_pMedium->hGlobal = hMemory;
			return(S_OK);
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

	std::filesystem::path file(C_WINDOW& _Window, const std::wstring& _sName, const std::wstring& _sText)
	{
		const std::filesystem::path Path = _Window.App.Root() / _sName;
		std::ofstream Stream(Path, std::ios::binary);
		const std::string Bytes = utf8_of(_sText);
		Stream.write(Bytes.data(), static_cast<std::streamsize>(Bytes.size()));
		Stream.close();
		REQUIRE(Stream.good());
		return(Path);
	}

	void drop_files(C_WINDOW& _Window, const std::vector<std::filesystem::path>& _Paths)
	{
		C_FILES Data(_Paths);
		IDropTarget* pTarget = _Window.Page().Editor().DropTargetForTest();
		REQUIRE(pTarget != nullptr);
		POINT Screen{ 20, 20 };
		::ClientToScreen(_Window.Editor(), &Screen);
		const POINTL Where{ Screen.x, Screen.y };
		DWORD nEffect = DROPEFFECT_COPY;
		REQUIRE(pTarget->DragEnter(&Data, MK_LBUTTON, Where, &nEffect) == S_OK);
		REQUIRE(nEffect == DROPEFFECT_COPY);
		REQUIRE(pTarget->Drop(&Data, MK_LBUTTON, Where, &nEffect) == S_OK);
		C_APP_FIXTURE::Pump();
	}

	// 연결된 카드를 저장해 두고 더 쳐서 더티로 만든다.
	void open_dirty(C_WINDOW& _Window, const std::string& _sCardId, const std::wstring& _sMore)
	{
		REQUIRE(_Window.Window().OpenCard(_sCardId));
		send_message(_Window.Editor(), EM_SETSEL, static_cast<WPARAM>(-1), -1);
		_Window.Type(_sMore);
		REQUIRE(_Window.Page().HasDirtySession());
	}
}

// 대응 원본: tests/ui/test_card_context_menu.py::test_delete_dirty_open_card_releases_editor_and_keeps_recovery_draft
TEST_CASE("PLAN-W6-0009 delete of a dirty open card releases the editor and keeps the recovery draft",
	"[W6-delete-drop][PLAN-W6-0009]")
{
	C_WINDOW W({ L"삭제할 편집 카드" });
	open_dirty(W, W.Cards[0], L" 저장분");
	// 원본은 이탈 게이트를 "저장 없이 통과" 로 바꿔 끼운다. 여기서는 게이트의 마지막 저장 알림
	// (질문 전 저장 1회 + 승인 저장 1회) 뒤에 다시 쳐서 더티인 채 삭제 경로에 들어가게 한다.
	int nNotices = 0;
	W.Page().SetChangeNotifier([&]()
		{
			if (++nNotices == 2) { W.Replace(L"삭제 뒤에도 남겨야 할 복구 초안"); }
		});

	REQUIRE(W.Page().DeleteCards({ W.Cards[0] }));

	CHECK(W.Deleted(W.Cards[0]));
	CHECK_FALSE(W.Page().HasSession());
	CHECK(W.Text().empty());
	const auto Drafts = W.App.Drafts(W.sDocumentId);
	REQUIRE(Drafts.size() == 1);
	CHECK(Drafts.front().sCardId == W.Cards[0]);
	CHECK(Drafts.front().sDraftText == u8"삭제 뒤에도 남겨야 할 복구 초안"_s);
	CHECK_FALSE(W.App.App().DraftCoordinator().Session(Drafts.front().sId).has_value());
}

// 대응 원본: tests/ui/test_card_context_menu.py::test_delete_dirty_open_card_auto_saves_before_soft_delete
TEST_CASE("PLAN-W6-0010 delete of a dirty open card saves before the soft delete",
	"[W6-delete-drop][PLAN-W6-0010]")
{
	C_WINDOW W({ L"자동저장 뒤 삭제할 카드" });
	REQUIRE(W.Window().OpenCard(W.Cards[0]));
	W.Replace(L"삭제 직전에 자동 저장할 본문");
	const std::size_t nRevisions = W.App.RevisionCount(W.Cards[0]);

	REQUIRE(W.Page().DeleteCards({ W.Cards[0] }));

	CHECK(W.App.Card(W.Cards[0]).sBody == u8"삭제 직전에 자동 저장할 본문"_s);
	CHECK(W.Deleted(W.Cards[0]));
	CHECK(W.App.RevisionCount(W.Cards[0]) == nRevisions + 1);
	CHECK_FALSE(W.Page().HasSession());
	CHECK(W.List().Projection()->RowCount() == 0);
	CHECK(W.App.nLeaveAsks == 0);
}

// 대응 원본: tests/ui/test_card_drag.py::test_drag_body_provider_uses_editor_text_for_connected_dirty_card
TEST_CASE("PLAN-W6-0011 dragging the connected dirty card carries the editor text",
	"[W6-delete-drop][PLAN-W6-0011]")
{
	C_WINDOW W({ L"A", L"B" });
	open_dirty(W, W.Cards[0], L" dirty");
	std::vector<std::wstring> Received;
	W.List().SetDragRunner([&](IDataObject* _pData, IDropSource*, DWORD, DWORD* _pEffect) -> HRESULT
		{
			FORMATETC Format{ CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
			STGMEDIUM Medium{};
			REQUIRE(_pData->GetData(&Format, &Medium) == S_OK);
			Received.emplace_back(static_cast<const wchar_t*>(::GlobalLock(Medium.hGlobal)));
			::GlobalUnlock(Medium.hGlobal);
			::ReleaseStgMedium(&Medium);
			*_pEffect = DROPEFFECT_NONE;
			return(DRAGDROP_S_CANCEL);
		});

	W.Gesture(W.Cards[0]);

	CHECK(Received == std::vector<std::wstring>{ L"A dirty" });
}

// 대응 원본: tests/ui/test_card_drag.py::test_dirty_target_shows_three_choices_with_real_modal
TEST_CASE("PLAN-W6-0012 the dirty drag delete box shows the three original choices",
	"[W6-delete-drop][PLAN-W6-0012][WTL-CAP-FI-072]")
{
	C_WINDOW W({ L"A", L"B" });
	open_dirty(W, W.Cards[0], L" dirty");
	// 빈 함수면 페이지의 진짜 상자가 뜬다.
	W.Page().SetDragDeletePrompt({});
	g_Box = S_BOX_SEEN{};

	W.DragDelete(W.Cards[0], []() { ::SetTimer(nullptr, 0, 50, &box_timer); });

	CHECK(g_Box.nSeen == 1);
	CHECK(g_Box.sTitle == L"편집 중인 카드 삭제");
	CHECK(g_Box.Buttons == std::vector<std::wstring>{ L"저장 후 삭제", L"그대로 삭제", L"취소" });
	CHECK(g_Box.bLabelsFit);
	CHECK_FALSE(W.Deleted(W.Cards[0]));
}

// 대응 원본: tests/ui/test_card_drag.py::test_save_then_delete_uses_post_save_revision
TEST_CASE("PLAN-W6-0013 save then delete uses the revision written by the save",
	"[W6-delete-drop][PLAN-W6-0013]")
{
	C_WINDOW W({ L"A", L"B" });
	open_dirty(W, W.Cards[0], L" saved");
	REQUIRE(W.Page().Protect());
	REQUIRE(W.App.Drafts(W.sDocumentId).size() == 1);
	const auto sOriginal = W.App.Card(W.Cards[0]).sCurrentRevisionId;
	int nAsked = 0;
	W.Page().SetDragDeletePrompt([&](HWND) { ++nAsked; return(E_DELETE::Save); });

	W.DragDelete(W.Cards[0]);

	CHECK(nAsked == 1);
	CHECK(W.Deleted(W.Cards[0]));
	CHECK(W.App.Card(W.Cards[0]).sCurrentRevisionId != sOriginal);
	CHECK(W.App.Card(W.Cards[0]).sBody == "A saved");
	CHECK(W.App.Drafts(W.sDocumentId).empty());
	CHECK(W.Errors.empty());
}

// 대응 원본: tests/ui/test_card_drag.py::test_discard_delete_leaves_no_recovery_candidate
TEST_CASE("PLAN-W6-0014 discard delete leaves no recovery candidate", "[W6-delete-drop][PLAN-W6-0014]")
{
	C_WINDOW W({ L"A", L"B" });
	open_dirty(W, W.Cards[0], L" discarded");
	REQUIRE(W.Page().Protect());
	REQUIRE(W.App.Drafts(W.sDocumentId).size() == 1);
	W.Page().SetDragDeletePrompt([](HWND) { return(E_DELETE::Discard); });

	W.DragDelete(W.Cards[0]);

	CHECK(W.Deleted(W.Cards[0]));
	CHECK(W.App.Card(W.Cards[0]).sBody == "A");
	CHECK(W.App.Drafts(W.sDocumentId).empty());
	CHECK(W.Candidates().empty());
	CHECK_FALSE(W.Page().HasSession());
}

// 대응 원본: tests/ui/test_card_drag.py::test_clean_delete_discards_previously_protected_draft
TEST_CASE("PLAN-W6-0015 clean delete discards the previously protected draft",
	"[W6-delete-drop][PLAN-W6-0015]")
{
	C_WINDOW W({ L"A", L"B" });
	REQUIRE(W.Window().OpenCard(W.Cards[0]));
	send_message(W.Editor(), EM_SETSEL, static_cast<WPARAM>(-1), -1);
	REQUIRE(W.Page().Editor().InsertText(L" temporary", E_TEXT_INPUT_SOURCE::Paste));
	REQUIRE(W.Page().Protect());
	REQUIRE(W.App.Drafts(W.sDocumentId).size() == 1);
	send_message(W.Editor(), WM_UNDO, 0, 0);
	REQUIRE(W.Text() == L"A");
	REQUIRE_FALSE(W.Page().HasDirtySession());
	W.Page().SetDragDeletePrompt([](HWND) -> E_DELETE { FAIL("깨끗한 카드는 묻지 않는다"); return(E_DELETE::Cancel); });

	W.DragDelete(W.Cards[0]);

	CHECK(W.Deleted(W.Cards[0]));
	CHECK(W.App.Drafts(W.sDocumentId).empty());
	CHECK(W.Candidates().empty());
}

// 대응 원본: tests/ui/test_card_drag.py::test_discard_delete_failure_matrix
TEST_CASE("PLAN-W6-0016 a failed discard delete keeps the card the draft and the text",
	"[W6-delete-drop][PLAN-W6-0016]")
{
	C_WINDOW W({ L"A", L"B" });
	open_dirty(W, W.Cards[0], L" keep");
	REQUIRE(W.Page().Protect());
	W.Page().SetDragDeletePrompt([](HWND) { return(E_DELETE::Discard); });
	W.App.Execute("CREATE TRIGGER deny_delete BEFORE UPDATE OF deleted_at_us ON cards "
		"BEGIN SELECT RAISE(ABORT, 'injected'); END");

	W.DragDelete(W.Cards[0]);

	CHECK_FALSE(W.Deleted(W.Cards[0]));
	CHECK(W.App.Drafts(W.sDocumentId).size() == 1);
	CHECK(W.Page().HasSession());
	CHECK(W.Text() == L"A keep");
	REQUIRE(W.Errors.size() == 1);
	CHECK(W.Errors.front().first == L"카드 삭제 실패");
}

// 대응 원본: tests/ui/test_card_drag.py::test_delete_other_card_only_protects_current_dirty_editor
TEST_CASE("PLAN-W6-0017 deleting another card only protects the dirty editor",
	"[W6-delete-drop][PLAN-W6-0017]")
{
	C_WINDOW W({ L"A", L"B" });
	open_dirty(W, W.Cards[0], L" dirty");
	const std::size_t nRevisions = W.App.RevisionCount(W.Cards[0]);

	W.DragDelete(W.Cards[1]);

	CHECK(W.Deleted(W.Cards[1]));
	CHECK(W.App.RevisionCount(W.Cards[0]) == nRevisions);
	const auto Drafts = W.App.Drafts(W.sDocumentId);
	REQUIRE(Drafts.size() == 1);
	CHECK(Drafts.front().sCardId == W.Cards[0]);
	CHECK(W.Page().HasSession());
	CHECK(W.Text() == L"A dirty");
}

// 대응 원본: tests/ui/test_card_drag.py::test_cas_mismatch_refuses_drag_delete
TEST_CASE("PLAN-W6-0018 a card advanced elsewhere refuses the drag delete",
	"[W6-delete-drop][PLAN-W6-0018]")
{
	C_WINDOW W({ L"A", L"B" });
	W.DragDelete(W.Cards[0], [&]()
		{
			// 다른 편집기가 누름과 놓기 사이에 같은 카드를 저장한다.
			app::C_DRAFT_COORDINATOR& Drafts = W.App.App().DraftCoordinator();
			const auto Opened = Drafts.OpenCard(W.App.Card(W.Cards[0]));
			REQUIRE(Opened.Session);
			REQUIRE(Drafts.UpdateSession(Opened.Session->sDraftId, "A advanced", 0).eOutcome ==
				app::E_DRAFT_OUTCOME::Ok);
			REQUIRE(W.App.App().SaveCoordinator().Save(Opened.Session->sDraftId).eOutcome ==
				app::E_SAVE_OUTCOME::Saved);
			Drafts.ReleaseSession(Opened.Session->sDraftId);
		});

	CHECK_FALSE(W.Deleted(W.Cards[0]));
	REQUIRE(W.Errors.size() == 1);
	CHECK(W.Errors.front().first == L"카드 삭제 거부");
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_drop_creates_one_card_per_file_in_url_order
// 원본의 이력 새로 고침 단언은 이력 화면 결선 전이라 옮기지 않았다.
TEST_CASE("PLAN-W7-0026 a drop creates one card per file in the dropped order",
	"[W6-delete-drop][PLAN-W7-0026][WTL-CAP-FI-076]")
{
	C_WINDOW W;
	const std::vector<std::filesystem::path> Paths{ file(W, L"third.md", L"URL 첫째"),
		file(W, L"first.txt", L"URL 둘째\r\n계속"), file(W, L"second.md", L"URL 셋째") };
	int nChanges = 0;
	W.Page().SetChangeNotifier([&nChanges]() { ++nChanges; });

	drop_files(W, Paths);

	std::vector<std::string> Bodies;
	for (const domain::S_CARD& Card : W.StoredCards()) { Bodies.push_back(Card.sBody); }
	CHECK(Bodies == std::vector<std::string>{ u8"URL 첫째"_s, u8"URL 둘째\r\n계속"_s, u8"URL 셋째"_s });
	CHECK_FALSE(W.Page().HasSession());
	CHECK(W.Text().empty());
	CHECK(nChanges == 1);
	CHECK(W.List().Projection()->RowCount() == 3);
	CHECK(W.Errors.empty());
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_dirty_card_save_failure_shows_one_real_modal_then_imports
// 질문 상자는 앱의 이탈 질문 주입 자리로 센다.
TEST_CASE("PLAN-W6-0032 a failed save asks once and then imports after discard",
	"[W6-delete-drop][PLAN-W6-0032]")
{
	C_WINDOW W({ L"base card" });
	open_dirty(W, W.Cards[0], L" dirty");
	W.DenySave();
	W.App.LeaveChoice = E_LEAVE::Discard;
	std::size_t nProtected = 0;
	W.App.OnAskLeave = [&]() { nProtected = W.App.Drafts(W.sDocumentId).size(); };
	const auto Path = file(W, L"after-discard.md", L"드롭 카드");

	drop_files(W, { Path });

	CHECK(W.App.nLeaveAsks == 1);
	// 질문 전에 초안이 보호돼 있어야 한다.
	CHECK(nProtected == 1);
	const auto Cards = W.StoredCards();
	REQUIRE(Cards.size() == 2);
	CHECK(Cards.back().eSource == domain::E_CARD_SOURCE::Import);
	CHECK(Cards.back().sBody == u8"드롭 카드"_s);
	CHECK(Cards.front().sBody == "base card");
	CHECK(W.Text() == L"드롭 카드");
	CHECK(W.List().Projection()->CurrentCardId() == Cards.back().sId);
	CHECK(W.Errors.empty());
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_zero_success_drop_preserves_connected_dirty_state
// 원본은 이탈 게이트를 저장 없이 통과시킨다. 여기서는 진짜 게이트가 먼저 저장하므로 리비전이 하나 는다.
TEST_CASE("PLAN-W6-0033 a drop that creates nothing keeps the connected editor",
	"[W6-delete-drop][PLAN-W6-0033]")
{
	C_WINDOW W({ L"committed" });
	open_dirty(W, W.Cards[0], L" dirty");
	const std::size_t nRevisions = W.App.RevisionCount(W.Cards[0]);
	W.App.Execute("CREATE TRIGGER deny_import BEFORE INSERT ON cards WHEN NEW.source = 'import' "
		"BEGIN SELECT RAISE(ABORT, 'injected'); END");
	const auto Path = file(W, L"creation-failure.txt", L"생성 실패 본문");

	drop_files(W, { Path });

	CHECK(W.StoredCards().size() == 1);
	CHECK(W.Page().HasSession());
	CHECK(W.Text() == L"committed dirty");
	CHECK(W.App.Card(W.Cards[0]).sBody == "committed dirty");
	CHECK(W.App.RevisionCount(W.Cards[0]) == nRevisions + 1);
	REQUIRE(W.Errors.size() == 1);
	CHECK(W.Errors.front().second.find(L"생성/연결 실패") != std::wstring::npos);
}

// 대응 원본: tests/ui/test_editor_split_and_last_tab.py::test_back_action_closes_editor_like_cancel
TEST_CASE("PLAN-W5-0018 the back command closes the editor like cancel", "[W6-delete-drop][PLAN-W5-0018]")
{
	C_WINDOW W({ L"뒤로 카드" });
	REQUIRE(W.Window().OpenCard(W.Cards[0]));
	W.Command(IDM_BACK);
	CHECK_FALSE(W.Page().HasSession());
	CHECK(W.Text().empty());
	CHECK(::GetFocus() == W.Editor());

	REQUIRE(W.Window().OpenCard(W.Cards[0]));
	W.Replace(L"저장하지 않은 편집");
	W.DenySave();
	W.App.LeaveChoice = E_LEAVE::Cancel;
	W.Command(IDM_BACK);
	CHECK(W.Page().HasSession());
	CHECK(W.Text() == L"저장하지 않은 편집");
	CHECK(::GetFocus() == W.Editor());
	CHECK(W.App.nLeaveAsks == 1);

	W.App.LeaveChoice = E_LEAVE::Discard;
	W.Command(IDM_BACK);
	CHECK_FALSE(W.Page().HasSession());
	CHECK(::GetFocus() == W.Editor());
	CHECK(W.App.Card(W.Cards[0]).sBody == u8"뒤로 카드"_s);
}

// 대응 원본: tests/ui/test_editor_split_and_last_tab.py::test_back_action_auto_saves_dirty_editor_and_adds_revision
TEST_CASE("PLAN-W6-0037 the back command saves the dirty editor and adds one revision",
	"[W6-delete-drop][PLAN-W6-0037]")
{
	C_WINDOW W({ L"뒤로 카드" });
	REQUIRE(W.Window().OpenCard(W.Cards[0]));
	W.Replace(L"뒤로가기 전에 자동 저장할 본문");
	const std::size_t nRevisions = W.App.RevisionCount(W.Cards[0]);

	W.Command(IDM_BACK);

	CHECK(W.App.Card(W.Cards[0]).sBody == u8"뒤로가기 전에 자동 저장할 본문"_s);
	CHECK(W.App.RevisionCount(W.Cards[0]) == nRevisions + 1);
	CHECK_FALSE(W.Page().HasSession());
	CHECK(::GetFocus() == W.Editor());
	CHECK(W.App.nLeaveAsks == 0);
}
