// W5 [W5-gesture]·[W5-ime-leave] - 창 명령(IDM_BACK·IDM_CARD_LIST)을 실제 C_MAIN 에 보낸다.
// 원본 대조 정본은 ui/main_window.py 의 _focus_card_list(back_action·card_list_action 의 공통 처분)다.
// 실입력은 만들지 않는다. Alt+Left 는 편집면 큐에 게시해 제품의 메시지 루프와 액셀러레이터 표를 돌린다.
#include <catch_amalgamated.hpp>

#include "pynote/harness/app_fixture.h"

#include "CCardList.h"
#include "CTextEditor.h"
#include "CDocumentPage.h"
#include "Resource.h"
#include "pynote/core/application/draft_coordinator.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/win32_harness.h"

#include <imm.h>

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace
{
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::send_message;
	using pynote::harness::literals::operator""_s;

	std::wstring window_text(HWND _hWnd)
	{
		std::wstring Text(static_cast<std::size_t>(::GetWindowTextLengthW(_hWnd)) + 1, L'\0');
		Text.resize(static_cast<std::size_t>(::GetWindowTextW(_hWnd, Text.data(), static_cast<int>(Text.size()))));
		return(Text);
	}

	// 원본 test_clean_connected_preedit_blocks_every_leave_entrypoint 의 앞부분이 남기는 기준이다.
	struct S_PREEDIT_BASE
	{
		std::string sDraftId;
		std::string sCardId;
		std::size_t nRevisions{ 0 };
	};

	// 문서 하나를 가진 창 하나. _bCard 면 열지 않은 카드 한 장이 있다.
	class C_COMMAND_WINDOW
	{
	public:
		explicit C_COMMAND_WINDOW(bool _bCard = false)
		{
			m_sDocumentId = App.CreateDocument(u8"명령 문서"_s, 1);
			if (_bCard) { App.CreateCard(m_sDocumentId, u8"열지 않은 카드"_s); }
			App.WithDatabase([this](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
				{
					domain::S_WORKSPACE_WINDOW Saved;
					REQUIRE(_Repositories.SaveWorkspaceWindow("window-0", { m_sDocumentId }, m_sDocumentId,
						&Saved) == storage::E_REPO_RESULT::Ok);
				});
			App.Start();
			REQUIRE(App.WindowCount() == 1);
			REQUIRE(*this->Window().DocumentId() == m_sDocumentId);
		}

		C_MAIN& Window() { return(App.Window(0)); }
		C_DOCUMENT_PAGE& Page() { return(this->Window().DocumentPage()); }
		HWND Editor() { return(this->Page().EditorHwnd()); }
		HWND List() { return(this->Page().CardListHwnd()); }

		void Command(int _nCommand)
		{
			send_message(this->Window().m_hWnd, WM_COMMAND, MAKEWPARAM(_nCommand, 0), 0);
			C_APP_FIXTURE::Pump();
		}

		// 게시한 키를 제품 루프가 번역한다. 수식 키는 이 스레드의 키 상태만 바꾸고 되돌린다.
		void AltLeft()
		{
			BYTE Previous[256]{};
			REQUIRE(::GetKeyboardState(Previous) != FALSE);
			BYTE Keys[256]{};
			Keys[VK_MENU] = Keys[VK_LMENU] = 0x80;
			REQUIRE(::SetKeyboardState(Keys) != FALSE);
			const BOOL bPosted = ::PostMessageW(this->Editor(), WM_SYSKEYDOWN, VK_LEFT, 0x20000001);
			::PostQuitMessage(0);
			const int nResult = App.Run();
			::SetKeyboardState(Previous);
			REQUIRE(bPosted != FALSE);
			REQUIRE(nResult == 0);
			C_APP_FIXTURE::Pump();
		}

		// 원본 _paste(insertFromMimeData) 자리 - 사용자의 클립보드를 건드리지 않는다.
		void Paste(const std::wstring& _sText)
		{
			REQUIRE(this->Page().Editor().InsertText(_sText, E_TEXT_INPUT_SOURCE::Paste));
		}

		std::vector<domain::S_CARD> Cards()
		{
			std::vector<domain::S_CARD> Result;
			REQUIRE(App.App().Repositories().ListCards(m_sDocumentId, &Result) == storage::E_REPO_RESULT::Ok);
			return(Result);
		}

		// 깨끗한 연결 카드에 조합 글자만 띄운다. 초안 ID 는 한 번 보호해 읽고 저장해 다시 깨끗하게 한다.
		S_PREEDIT_BASE StartCleanPreedit()
		{
			this->Paste(L"clean IME 카드");
			::SendMessageW(this->Editor(), WM_CHAR, L'!', 1);
			REQUIRE(this->Page().Protect());
			const auto Drafts = App.Drafts(m_sDocumentId);
			REQUIRE(Drafts.size() == 1);
			REQUIRE(this->Page().Save());
			S_PREEDIT_BASE Base{ Drafts.front().sId, this->Cards().at(0).sId, 0 };
			Base.nRevisions = App.RevisionCount(Base.sCardId);

			auto pScript = std::make_shared<std::wstring>(L"ㅎ");
			this->Page().Editor().SetImeReader([pScript](HWND, LPARAM _lParam, auto* _pSnapshot) -> bool
				{
					if ((_lParam & GCS_COMPSTR) != 0) { _pSnapshot->sComposition = *pScript; }
					if ((_lParam & GCS_CURSORPOS) != 0) { _pSnapshot->nCompositionCursor = 1; }
					return(true);
				});
			::SendMessageW(this->Editor(), WM_IME_STARTCOMPOSITION, 0, 0);
			::SendMessageW(this->Editor(), WM_IME_COMPOSITION, 0, GCS_COMPSTR | GCS_CURSORPOS);
			const auto Session = App.App().DraftCoordinator().Session(Base.sDraftId);
			REQUIRE(Session);
			REQUIRE_FALSE(Session->bDirty);
			REQUIRE(App.App().DraftCoordinator().IsImeComposing(Base.sDraftId));
			return(Base);
		}

		// 원본 시험의 뒷부분: 같은 세션·카드, 조합 유지, 새 리비전·대화상자 없음. 조합을 비우면 풀린다.
		void RequirePreeditHeld(const S_PREEDIT_BASE& _Base)
		{
			REQUIRE(this->Page().HasSession());
			const auto Session = App.App().DraftCoordinator().Session(_Base.sDraftId);
			REQUIRE(Session);
			REQUIRE(Session->sCardId == std::optional<std::string>(_Base.sCardId));
			REQUIRE(App.App().DraftCoordinator().IsImeComposing(_Base.sDraftId));
			REQUIRE(this->Page().Editor().IsComposing());
			REQUIRE(window_text(this->Editor()) == L"clean IME 카드!");
			REQUIRE(App.RevisionCount(_Base.sCardId) == _Base.nRevisions);
			REQUIRE(App.nLeaveAsks == 0);
			REQUIRE(App.Messages.empty());
			::SendMessageW(this->Editor(), WM_IME_COMPOSITION, 0, 0);
			::SendMessageW(this->Editor(), WM_IME_ENDCOMPOSITION, 0, 0);
			REQUIRE_FALSE(App.App().DraftCoordinator().IsImeComposing(_Base.sDraftId));
		}

		C_APP_FIXTURE App;

	private:
		std::string m_sDocumentId;
	};
}

// 대응 원본: tests/ui/test_editor_split_and_last_tab.py::test_back_action_without_session_focuses_card_list
TEST_CASE("PLAN-W5-0019 back action without a session focuses the card list",
	"[W5-gesture][PLAN-W5-0019][WTL-CAP-FI-097]")
{
	C_COMMAND_WINDOW Fixture(true);
	const HWND hPane = ::GetParent(Fixture.Editor());
	::SetFocus(Fixture.Editor());
	REQUIRE_FALSE(Fixture.Page().HasSession());
	Fixture.Command(IDM_BACK);
	REQUIRE(::GetFocus() == Fixture.List());
	REQUIRE_FALSE(Fixture.Page().HasSession());
	// 원본 분할기의 둘째 칸: 편집면은 목록 pane 오른쪽의 편집 pane 에 그대로 있다.
	REQUIRE(::GetParent(Fixture.Editor()) == hPane);
	RECT ListPane{};
	RECT EditorPane{};
	::GetWindowRect(::GetParent(Fixture.List()), &ListPane);
	::GetWindowRect(hPane, &EditorPane);
	REQUIRE(EditorPane.left >= ListPane.right);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_connected_close_paths_focus_editor (escape-action)
TEST_CASE("PLAN-W5-0041 connected escape action close focuses the editor",
	"[W5-gesture][PLAN-W5-0041][WTL-CAP-FI-097]")
{
	C_COMMAND_WINDOW Fixture;
	Fixture.Paste(L"escape-action");
	REQUIRE(Fixture.Page().HasSession());
	Fixture.Command(IDM_BACK);
	REQUIRE(::GetFocus() == Fixture.Editor());
	REQUIRE_FALSE(Fixture.Page().HasSession());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_connected_close_paths_focus_editor (alt-left-action)
TEST_CASE("PLAN-W5-0042 connected Alt Left action close focuses the editor",
	"[W5-gesture][PLAN-W5-0042][WTL-CAP-FI-097]")
{
	C_COMMAND_WINDOW Fixture;
	Fixture.Paste(L"alt-left-action");
	::SetFocus(Fixture.Editor());
	REQUIRE(Fixture.Page().HasSession());
	Fixture.AltLeft();
	REQUIRE(::GetFocus() == Fixture.Editor());
	REQUIRE_FALSE(Fixture.Page().HasSession());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_surface_list_actions_focus_list (escape-action)
TEST_CASE("PLAN-W5-0043 empty surface escape action focuses the list",
	"[W5-gesture][PLAN-W5-0043][WTL-CAP-FI-097]")
{
	C_COMMAND_WINDOW Fixture;
	::SetFocus(Fixture.Editor());
	REQUIRE_FALSE(Fixture.Page().HasSession());
	Fixture.Command(IDM_BACK);
	REQUIRE(::GetFocus() == Fixture.List());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_surface_list_actions_focus_list (card-list-action)
TEST_CASE("PLAN-W5-0044 empty surface card list action focuses the list",
	"[W5-gesture][PLAN-W5-0044][WTL-CAP-FI-097]")
{
	C_COMMAND_WINDOW Fixture;
	::SetFocus(Fixture.Editor());
	REQUIRE_FALSE(Fixture.Page().HasSession());
	Fixture.Command(IDM_CARD_LIST);
	REQUIRE(::GetFocus() == Fixture.List());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_clean_connected_preedit_blocks_every_leave_entrypoint (escape)
TEST_CASE("PLAN-W5-0050 clean connected preedit blocks the escape leave",
	"[W5-ime-leave][PLAN-W5-0050][WTL-CAP-TI-004]")
{
	C_COMMAND_WINDOW Fixture;
	const S_PREEDIT_BASE Base = Fixture.StartCleanPreedit();
	Fixture.Command(IDM_BACK);
	Fixture.RequirePreeditHeld(Base);
}

// 대응 원본 없음. card_list_action 은 back_action 과 같은 처분이다 - 연결 카드는 닫고 편집면으로 온다.
TEST_CASE("W5 app card list command closes a connected card onto the editor",
	"[W5-gesture][WTL-CAP-FI-097]")
{
	C_COMMAND_WINDOW Fixture;
	Fixture.Paste(L"card-list-action");
	REQUIRE(Fixture.Page().HasSession());
	Fixture.Command(IDM_CARD_LIST);
	REQUIRE(::GetFocus() == Fixture.Editor());
	REQUIRE_FALSE(Fixture.Page().HasSession());
}

// 대응 원본 없음. 같은 처분의 조합 거부다.
TEST_CASE("W5 app card list command is refused while composing",
	"[W5-ime-leave][WTL-CAP-TI-004]")
{
	C_COMMAND_WINDOW Fixture;
	const S_PREEDIT_BASE Base = Fixture.StartCleanPreedit();
	Fixture.Command(IDM_CARD_LIST);
	Fixture.RequirePreeditHeld(Base);
}

// 대응 원본 없음. 창 닫기와 앱 종료의 조합 거부 - 원본 protect_open_pages 의 상자로 알리고 조합이
// 끝난 뒤의 닫기는 통과한다.
TEST_CASE("W5 app close and quit while composing report the refusal and succeed afterwards",
	"[W5-ime-leave][WTL-CAP-TI-004]")
{
	C_COMMAND_WINDOW Fixture;
	const S_PREEDIT_BASE Base = Fixture.StartCleanPreedit();
	const HWND hWindow = Fixture.Window().m_hWnd;
	const bool bQuit = GENERATE(false, true);
	CAPTURE(bQuit);
	const auto request = [&]()
	{
		if (bQuit) { send_message(hWindow, WM_COMMAND, MAKEWPARAM(IDM_EXIT, 0), 0); }
		else { send_message(hWindow, WM_CLOSE, 0, 0); }
	};
	request();
	C_APP_FIXTURE::Pump();
	REQUIRE(::IsWindow(hWindow));
	REQUIRE(Fixture.App.Messages.size() == 1);
	REQUIRE(Fixture.App.Messages[0].hParent == hWindow);
	REQUIRE(Fixture.App.Messages[0].sTitle == L"초안 보호 실패");
	Fixture.App.Messages.clear();
	Fixture.RequirePreeditHeld(Base);
	request();
	REQUIRE_FALSE(::IsWindow(hWindow));
	REQUIRE(Fixture.App.Messages.empty());
}

// 대응 원본 없음. _focus_card_list 의 이력 화면 갈래 - 닫지 않고 카드 화면의 목록으로만 돌아온다.
TEST_CASE("W5 app commands in the history view return to the cards without closing",
	"[W5-gesture][WTL-CAP-FI-097]")
{
	C_COMMAND_WINDOW Fixture;
	Fixture.Paste(L"history view card");
	const std::string sCardId = Fixture.Cards().at(0).sId;
	for (const int nCommand : { IDM_BACK, IDM_CARD_LIST })
	{
		CAPTURE(nCommand);
		Fixture.Page().ShowHistory();
		REQUIRE(Fixture.Page().IsHistoryVisible());
		Fixture.Command(nCommand);
		REQUIRE_FALSE(Fixture.Page().IsHistoryVisible());
		REQUIRE(Fixture.Page().HasSession());
		REQUIRE(::GetFocus() == Fixture.List());
		REQUIRE(Fixture.Page().CardList().Projection()->CurrentCardId() == std::optional<std::string>(sCardId));
	}
}
