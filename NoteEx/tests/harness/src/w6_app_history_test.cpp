#include <catch_amalgamated.hpp>

#include "pynote/harness/app_fixture.h"

#include "CCardList.h"
#include "CHistoryView.h"
#include "Resource.h"
#include "pynote/core/application/history_service.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"

#include <CommCtrl.h>

#include <string>
#include <vector>

// 이력 화면이 실제 앱 창에 결선된 모습이다. 화면 부품 자체의 시험은 w7_history_view_test 에 있다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::literals::operator""_s;

	struct S_SEED
	{
		std::string sDocumentId;
		std::string sCardId;
		std::string sOtherDocumentId;
	};

	// 창 하나가 문서를 열고, 다른 문서 하나가 더 있다.
	S_SEED start(C_APP_FIXTURE& _Fixture)
	{
		S_SEED Seed;
		Seed.sDocumentId = _Fixture.CreateDocument(u8"이력 문서"_s, 2);
		Seed.sCardId = _Fixture.CreateCard(Seed.sDocumentId, u8"처음 본문"_s);
		Seed.sOtherDocumentId = _Fixture.CreateDocument(u8"다른 문서"_s, 1);
		_Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
		{
			domain::S_WORKSPACE_WINDOW Saved;
			REQUIRE(_Repositories.SaveWorkspaceWindow("window-0", { Seed.sDocumentId }, Seed.sDocumentId,
				&Saved) == storage::E_REPO_RESULT::Ok);
		});
		_Fixture.Start();
		return(Seed);
	}

	void command(C_MAIN& _Window, UINT _nId)
	{
		::SendMessageW(_Window.m_hWnd, WM_COMMAND, _nId, 0);
		C_APP_FIXTURE::Pump();
	}

	// 카드를 열어 한 번 저장해 리비전 둘을 만들고, 저장하지 않은 글자를 남긴다.
	void make_dirty_with_two_revisions(C_APP_FIXTURE& _Fixture, C_MAIN& _Window, const S_SEED& _Seed)
	{
		REQUIRE(_Window.OpenCard(_Seed.sCardId));
		_Fixture.Type(_Window, L" 둘");
		command(_Window, IDM_SAVE_CARD);
		_Fixture.Type(_Window, L" 셋");
		REQUIRE(_Window.DocumentPage().HasDirtySession());
		REQUIRE(_Fixture.RevisionCount(_Seed.sCardId) == 2);
	}

	// 이력 화면에서 이전 리비전을 고르고 복구 단추를 누른다.
	void restore_older_revision(C_MAIN& _Window)
	{
		C_HISTORY_VIEW& View = _Window.DocumentPage().History();
		const HWND hList = View.RevisionListHwnd();
		REQUIRE(ListView_GetItemCount(hList) == 2);
		ListView_SetItemState(hList, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
		ListView_SetItemState(hList, 1, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
		C_APP_FIXTURE::Pump();
		REQUIRE(::IsWindowEnabled(View.RestoreButtonHwnd()));
		::SendMessageW(View.RestoreButtonHwnd(), BM_CLICK, 0, 0);
		C_APP_FIXTURE::Pump();
	}

	std::wstring text_of(HWND _hWnd)
	{
		std::wstring sText(static_cast<std::size_t>(::GetWindowTextLengthW(_hWnd)) + 1, L'\0');
		sText.resize(static_cast<std::size_t>(
			::GetWindowTextW(_hWnd, sText.data(), static_cast<int>(sText.size()))));
		return(sText);
	}

	bool contains(const std::wstring& _sText, const std::wstring& _sPart)
	{
		return(_sText.find(_sPart) != std::wstring::npos);
	}
}

// 대응 원본: tests/ui/test_editor_split_and_last_tab.py::test_editor_survives_history_round_trip
TEST_CASE("PLAN-W7-0030 the editor keeps its card through a history round trip", "[W7-history][PLAN-W7-0030]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = start(Fixture);
	C_MAIN& Window = Fixture.Window(0);
	C_DOCUMENT_PAGE& Page = Window.DocumentPage();
	REQUIRE(Window.OpenCard(Seed.sCardId));
	const HWND hEditor = Page.EditorHwnd();

	command(Window, IDM_HISTORY);
	REQUIRE(Page.IsHistoryVisible());
	command(Window, IDM_BACK);

	REQUIRE_FALSE(Page.IsHistoryVisible());
	CHECK(Page.HasSession());
	CHECK(Page.EditorHwnd() == hEditor);
	CHECK(::IsWindowVisible(hEditor));
	// 같은 카드에 이어져 있다 - 이어 쓴 글이 그 카드에 저장된다.
	Fixture.Type(Window, L" 이어 씀");
	command(Window, IDM_SAVE_CARD);
	const std::string sBody = Fixture.Card(Seed.sCardId).sBody;
	CHECK(sBody.find(u8"처음 본문"_s) != std::string::npos);
	CHECK(sBody.find(u8"이어 씀"_s) != std::string::npos);
}

// 대응 원본: tests/ui/test_card_wheel_browse.py::test_browsing_does_not_rebuild_the_hidden_history_view
TEST_CASE("PLAN-W7-0023 wheel browsing does not rebuild the hidden history view", "[W7-history][PLAN-W7-0023]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = start(Fixture);
	for (int i = 0; i < 8; ++i) { Fixture.CreateCard(Seed.sDocumentId, "browse body " + std::to_string(i)); }
	C_MAIN& Window = Fixture.Window(0);
	C_DOCUMENT_PAGE& Page = Window.DocumentPage();
	REQUIRE(Page.Refresh());
	const HWND hList = Page.CardListHwnd();
	::SendMessageW(hList, LB_SETCURSEL, 0, 0);
	RECT Bounds{};
	REQUIRE(::GetWindowRect(hList, &Bounds));
	const LPARAM lCentre = MAKELPARAM((Bounds.left + Bounds.right) / 2, (Bounds.top + Bounds.bottom) / 2);

	for (int i = 0; i < 6; ++i)
	{
		::SendMessageW(hList, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(-WHEEL_DELTA)), lCentre);
	}
	const ULONGLONG nLimit = ::GetTickCount64() + 2000;
	while (!Page.HasSession() && ::GetTickCount64() < nLimit)
	{
		C_APP_FIXTURE::Pump();
		::Sleep(5);
	}

	REQUIRE(Page.HasSession());
	const HWND hRevisions = Page.History().RevisionListHwnd();
	CHECK(ListView_GetItemCount(hRevisions) == 0);

	command(Window, IDM_HISTORY);

	REQUIRE(ListView_GetItemCount(hRevisions) == 1);
	ListView_SetItemState(hRevisions, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
	C_APP_FIXTURE::Pump();
	const std::optional<std::string> sCurrent = Page.CardList().Projection()->CurrentCardId();
	REQUIRE(sCurrent.has_value());
	const std::string sBody = Fixture.Card(*sCurrent).sBody;
	REQUIRE(sBody.starts_with("browse body "));
	CHECK(contains(text_of(Page.History().PreviewHwnd()), std::wstring(sBody.begin(), sBody.end())));
}

// 대응 원본: tests/ui/test_history_view.py::test_history_restore_stops_when_destructive_preflight_keeps_editing
TEST_CASE("PLAN-W6-0038 application history restore stops when destructive preflight keeps editing",
	"[W6-history][PLAN-W6-0038][WTL-CAP-FI-106]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = start(Fixture);
	C_MAIN& Window = Fixture.Window(0);
	make_dirty_with_two_revisions(Fixture, Window, Seed);
	// 원본 save_current -> False: 리비전 삽입을 막아 저장을 실패시킨다.
	Fixture.Execute("CREATE TRIGGER block_revision BEFORE INSERT ON card_revisions "
		"BEGIN SELECT RAISE(ABORT, 'blocked'); END");
	command(Window, IDM_HISTORY);

	restore_older_revision(Window);

	CHECK(Fixture.nHistoryRestoreAsks == 1);
	CHECK(Fixture.nLeaveAsks == 1);
	CHECK(Fixture.HistoryFailures ==
		std::vector<std::wstring>{ L"계속 편집을 선택해 이력 복구를 취소했습니다." });
	CHECK(Fixture.RevisionCount(Seed.sCardId) == 2);
	CHECK(Window.DocumentPage().HasDirtySession());
}

// 대응 원본: tests/ui/test_history_view.py::test_history_restore_auto_saves_dirty_editor_before_restore
TEST_CASE("PLAN-W6-0039 application history restore auto saves dirty editor before restore",
	"[W6-history][PLAN-W6-0039][WTL-CAP-FI-106]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = start(Fixture);
	C_MAIN& Window = Fixture.Window(0);
	make_dirty_with_two_revisions(Fixture, Window, Seed);
	command(Window, IDM_HISTORY);

	restore_older_revision(Window);

	CHECK(Fixture.nLeaveAsks == 0);
	CHECK(Fixture.HistoryFailures.empty());
	CHECK(Fixture.RevisionCount(Seed.sCardId) == 4);
	CHECK(Fixture.Card(Seed.sCardId).sBody == u8"처음 본문"_s);
	std::vector<domain::S_CARD_REVISION> Revisions;
	REQUIRE(Fixture.App().Repositories().ListRevisions(Seed.sCardId, &Revisions) == storage::E_REPO_RESULT::Ok);
	std::size_t nSavedDrafts = 0;
	for (const domain::S_CARD_REVISION& Revision : Revisions)
	{
		if (Revision.sBody == u8"처음 본문 둘 셋"_s) { ++nSavedDrafts; }
	}
	CHECK(nSavedDrafts == 1);
	CHECK(ListView_GetItemCount(Window.DocumentPage().History().RevisionListHwnd()) == 4);
}

// 대응 원본: tests/ui/test_history_view.py::test_save_conflict_signal_uses_same_committed_draft_comparison_area
TEST_CASE("PLAN-W6-0040 application save conflict uses the same committed draft comparison area",
	"[W6-history][PLAN-W6-0040][WTL-CAP-FI-089]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = start(Fixture);
	C_MAIN& Window = Fixture.Window(0);
	make_dirty_with_two_revisions(Fixture, Window, Seed);
	// 다른 경로가 카드를 먼저 확정해 편집 중인 초안의 기준 리비전이 낡는다.
	std::vector<domain::S_CARD_REVISION> Revisions;
	REQUIRE(Fixture.App().Repositories().ListRevisions(Seed.sCardId, &Revisions) == storage::E_REPO_RESULT::Ok);
	int nId = 0;
	application::C_HISTORY_SERVICE Other(Fixture.App().Database(), Fixture.App().Repositories(),
		[]() { return(std::int64_t{ 100 }); }, [&nId]() { return("other-" + std::to_string(++nId)); });
	const std::string sFirstRevision = Revisions[0].sBody == u8"처음 본문"_s ? Revisions[0].sId : Revisions[1].sId;
	application::S_RESTORE_RESULT Restored;
	REQUIRE(Other.Restore(Seed.sCardId, sFirstRevision, &Restored) == application::E_HISTORY_RESULT::Ok);

	command(Window, IDM_SAVE_CARD);

	C_DOCUMENT_PAGE& Page = Window.DocumentPage();
	C_HISTORY_VIEW& View = Page.History();
	CHECK(Page.HasSaveFailed());
	CHECK_FALSE(Page.IsHistoryVisible());
	CHECK(::IsWindowVisible(Page.EditorHwnd()));
	CHECK(View.ActiveTab() == C_HISTORY_VIEW::TAB_REVISIONS);
	CHECK((::GetWindowLongPtrW(View.NoticeHwnd(), GWL_STYLE) & WS_VISIBLE) != 0);
	CHECK(contains(text_of(View.PreviewHwnd()), L"[현재 확정본]"));
	CHECK(contains(text_of(View.DiffHwnd()), L"+ 처음 본문 둘 셋"));
	CHECK_FALSE(::IsWindowEnabled(View.RestoreButtonHwnd()));
}

// 대응 원본: 없음. 원본 mode_stack 전환과 back_action 을 실제 창에서 잇는 결선 시험이다. pytest node ID 는 존재하지 않는다.
TEST_CASE("W6 application history covers the workspace, saves in place and goes back to the card list",
	"[W6-history][WTL-CAP-FI-106][WTL-CAP-FI-025]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = start(Fixture);
	C_MAIN& Window = Fixture.Window(0);
	C_DOCUMENT_PAGE& Page = Window.DocumentPage();
	REQUIRE(Window.OpenCard(Seed.sCardId));
	Fixture.Type(Window, L" 둘");

	command(Window, IDM_HISTORY);

	C_HISTORY_VIEW& View = Page.History();
	REQUIRE(Page.IsHistoryVisible());
	CHECK_FALSE(::IsWindowVisible(Page.CardListHwnd()));
	CHECK_FALSE(::IsWindowVisible(Page.EditorHwnd()));
	CHECK(::GetFocus() == View.TabHwnd());
	RECT Shown{};
	RECT ListPane{};
	RECT EditorPane{};
	RECT Panes{};
	::GetWindowRect(View.Hwnd(), &Shown);
	::GetWindowRect(::GetParent(Page.CardListHwnd()), &ListPane);
	::GetWindowRect(::GetParent(Page.EditorHwnd()), &EditorPane);
	::UnionRect(&Panes, &ListPane, &EditorPane);
	CHECK(::EqualRect(&Shown, &Panes));
	CHECK(ListView_GetItemCount(View.RevisionListHwnd()) == 1);

	// 찾기는 편집면의 키 처리라 이력 화면에서는 아무 일도 없다. 저장은 창 명령이라 그대로 돈다.
	command(Window, IDM_FIND);
	CHECK(::GetFocus() == View.TabHwnd());
	command(Window, IDM_SAVE_CARD);
	CHECK(Page.IsHistoryVisible());
	CHECK(ListView_GetItemCount(View.RevisionListHwnd()) == 2);

	command(Window, IDM_BACK);
	CHECK_FALSE(Page.IsHistoryVisible());
	CHECK(::IsWindowVisible(Page.EditorHwnd()));
	CHECK(::GetFocus() == Page.CardListHwnd());
	CHECK(Page.HasSession());
	CHECK(Fixture.nLeaveAsks == 0);
}

// 대응 원본: 없음. 원본은 문서마다 새 HistoryView 다 - 여기서는 다시 쓰는 화면이 앞 문서를 남기지 않는지 본다. pytest node ID 는 존재하지 않는다.
TEST_CASE("W6 application switching documents under the history view keeps nothing of the old card",
	"[W6-history][WTL-CAP-FI-106]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = start(Fixture);
	C_MAIN& Window = Fixture.Window(0);
	C_DOCUMENT_PAGE& Page = Window.DocumentPage();
	REQUIRE(Window.OpenCard(Seed.sCardId));
	command(Window, IDM_HISTORY);
	REQUIRE(ListView_GetItemCount(Page.History().RevisionListHwnd()) == 1);

	REQUIRE(Window.OpenDocumentLocal(Seed.sOtherDocumentId));
	C_APP_FIXTURE::Pump();

	CHECK_FALSE(Page.IsHistoryVisible());
	CHECK(::IsWindowVisible(Page.CardListHwnd()));
	CHECK(::IsWindowVisible(Page.EditorHwnd()));
	command(Window, IDM_HISTORY);
	REQUIRE(Page.IsHistoryVisible());
	CHECK(ListView_GetItemCount(Page.History().RevisionListHwnd()) == 0);
}
