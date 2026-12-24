#include <catch_amalgamated.hpp>

#include "pynote/harness/app_fixture.h"

#include "CCardList.h"
#include "CDocumentListDialog.h"
#include "CSearchDialog.h"
#include "CSettingsDialog.h"
#include "CTextEditor.h"
#include "Resource.h"
#include "pynote/core/application/workspace_state.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/win32_harness.h"

#include <algorithm>
#include <string>
#include <vector>

// 실제 창의 메뉴 명령으로 문서 목록·설정·검색 창을 여는 결선을 본다. 모달 창과 확인 대화상자는
// 픽스처의 대역이 받는다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace shell = pynote::shell;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::send_message;
	using pynote::harness::literals::operator""_s;
	using E_CONTROL = pynote::shell::E_SETTINGS_CONTROL;

	void command(C_MAIN& _Window, UINT _nId)
	{
		::SendMessageW(_Window.m_hWnd, WM_COMMAND, _nId, 0);
	}

	bool menu_checked(const C_MAIN& _Window, UINT _nId)
	{
		return((::GetMenuState(_Window.RuntimeMenu(), _nId, MF_BYCOMMAND) & MF_CHECKED) != 0);
	}

	bool contains(const std::vector<std::string>& _Ids, const std::string& _sId)
	{
		return(std::find(_Ids.begin(), _Ids.end(), _sId) != _Ids.end());
	}

	std::string editor_card(C_APP_FIXTURE& _Fixture, C_MAIN& _Window, const std::string& _sDocumentId)
	{
		REQUIRE(_Window.PersistState());
		application::C_WORKSPACE_STATE_STORE Store(
			_Fixture.App().Database(), _Fixture.App().Repositories(), _Window.WorkspaceId());
		application::S_DOCUMENT_UI_STATE State;
		REQUIRE(Store.LoadDocumentUiState(_sDocumentId, &State) == storage::E_REPO_RESULT::Ok);
		return(State.sEditorCardId.value_or(std::string{}));
	}

	void select_document(C_DOCUMENT_NAVIGATOR& _Navigator, const std::string& _sDocumentId)
	{
		const auto Ids = _Navigator.VisibleDocumentIds();
		const auto It = std::find(Ids.begin(), Ids.end(), _sDocumentId);
		REQUIRE(It != Ids.end());
		send_message(_Navigator.ListHwnd(), LB_SETCURSEL, static_cast<WPARAM>(It - Ids.begin()), 0);
		REQUIRE(_Navigator.CurrentDocumentId() == _sDocumentId);
	}

	// 창마다 문서 하나를 연다. 둘째 창의 문서 목록에서 첫 창의 문서를 고른다.
	struct S_OWNED_CHOICE
	{
		std::string sOwned;
		std::string sRequesting;
	};

	S_OWNED_CHOICE choose_owned_document(C_APP_FIXTURE& _Fixture)
	{
		S_OWNED_CHOICE Choice;
		Choice.sOwned = _Fixture.CreateDocument(u8"소유 문서"_s, 1);
		Choice.sRequesting = _Fixture.CreateDocument(u8"요청 문서"_s, 1);
		_Fixture.WithDatabase([&Choice](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
		{
			domain::S_WORKSPACE_WINDOW Saved;
			REQUIRE(_Repositories.SaveWorkspaceWindow("window-0", { Choice.sOwned }, Choice.sOwned,
				&Saved) == storage::E_REPO_RESULT::Ok);
			REQUIRE(_Repositories.SaveWorkspaceWindow("window-1", { Choice.sRequesting }, Choice.sRequesting,
				&Saved) == storage::E_REPO_RESULT::Ok);
		});
		_Fixture.Start();
		REQUIRE(_Fixture.WindowCount() == 2);
		REQUIRE(*_Fixture.Window(0).DocumentId() == Choice.sOwned);
		command(_Fixture.Window(1), IDM_DOCUMENT_LIST);
		select_document(_Fixture.Window(1).DocumentList().Navigator(), Choice.sOwned);
		_Fixture.Fronted.clear();
		return(Choice);
	}

	void check_owner_was_activated(C_APP_FIXTURE& _Fixture, const S_OWNED_CHOICE& _Choice)
	{
		CHECK(_Fixture.WindowCount() == 2);
		CHECK(*_Fixture.Window(0).DocumentId() == _Choice.sOwned);
		CHECK(*_Fixture.Window(1).DocumentId() == _Choice.sRequesting);
		CHECK(_Fixture.Fronted == std::vector<HWND>{ _Fixture.Window(0).m_hWnd });
		CHECK_FALSE(_Fixture.Window(1).DocumentList().IsVisible());
	}
}

// 대응 원본: tests/ui/test_multiwindow.py::test_dialog_open_activates_existing_owner_without_creating_window
TEST_CASE("PLAN-W7-0048 opening an owned document from the list activates its window", "[w7-app-dialogs][PLAN-W7-0048][WTL-CAP-FI-043]")
{
	C_APP_FIXTURE Fixture;
	const S_OWNED_CHOICE Choice = choose_owned_document(Fixture);

	REQUIRE(Fixture.Window(1).DocumentList().Navigator().ActivateCurrent());

	check_owner_was_activated(Fixture, Choice);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_dialog_new_window_open_checks_existing_owner_before_creation
TEST_CASE("PLAN-W7-0049 opening an owned document in a new window activates its window instead", "[w7-app-dialogs][PLAN-W7-0049][WTL-CAP-FI-044]")
{
	C_APP_FIXTURE Fixture;
	const S_OWNED_CHOICE Choice = choose_owned_document(Fixture);

	send_message(Fixture.Window(1).DocumentList().OpenNewHwnd(), BM_CLICK, 0, 0);

	check_owner_was_activated(Fixture, Choice);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_dialog_new_window_open_rejects_archived_document_without_window
TEST_CASE("PLAN-W7-0051 an archived document opens no window and the list stays", "[w7-app-dialogs][PLAN-W7-0051][WTL-CAP-FI-039]")
{
	C_APP_FIXTURE Fixture;
	const std::string sArchived = Fixture.CreateDocument(u8"보관 문서"_s, 1);
	const std::string sShown = Fixture.CreateDocument(u8"요청 문서"_s, 2);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(*Window.DocumentId() == sShown);
	command(Window, IDM_DOCUMENT_LIST);
	C_DOCUMENT_LIST_DIALOG& List = Window.DocumentList();
	REQUIRE(List.Navigator().ArchiveDocument(sArchived).bOk);
	List.Navigator().SetView(application::E_DOCUMENT_VIEW::Archived);
	select_document(List.Navigator(), sArchived);

	send_message(List.OpenNewHwnd(), BM_CLICK, 0, 0);

	CHECK(Fixture.WindowCount() == 1);
	CHECK(*Window.DocumentId() == sShown);
	CHECK(List.IsVisible());
}

// 대응 원본: tests/ui/test_multiwindow.py::test_dialog_stays_open_when_leave_gate_refuses_document_switch
TEST_CASE("PLAN-W6-0086 the list stays when the leave gate refuses the document switch", "[w7-app-dialogs][PLAN-W6-0086][WTL-CAP-NC-031]")
{
	C_APP_FIXTURE Fixture;
	const std::string sOther = Fixture.CreateDocument(u8"전환 대상"_s, 1);
	const std::string sShown = Fixture.CreateDocument(u8"쓰던 문서"_s, 1);
	const std::string sCard = Fixture.CreateCard(sShown, u8"본문"_s);
	Fixture.WithDatabase([&sShown](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
	{
		domain::S_WORKSPACE_WINDOW Saved;
		REQUIRE(_Repositories.SaveWorkspaceWindow("window-0", { sShown }, sShown, &Saved) ==
			storage::E_REPO_RESULT::Ok);
	});
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(sCard));
	Fixture.Type(Window, L" 고침");
	// 저장이 실패하면 이탈을 묻는다. 대역의 기본 답은 취소다.
	Fixture.Execute(u8"CREATE TRIGGER deny_save BEFORE UPDATE OF body ON cards "
		u8"BEGIN SELECT RAISE(ABORT, 'injected save'); END"_s);
	command(Window, IDM_DOCUMENT_LIST);
	C_DOCUMENT_LIST_DIALOG& List = Window.DocumentList();
	select_document(List.Navigator(), sOther);

	List.Navigator().ActivateCurrent();

	CHECK(Fixture.nLeaveAsks == 1);
	CHECK(*Window.DocumentId() == sShown);
	CHECK(Window.DocumentPage().HasDirtySession());
	CHECK(List.IsVisible());
}

// 대응 원본: tests/ui/test_card_multi_selection.py::test_opening_settings_wires_the_dialog_back_to_the_window
TEST_CASE("PLAN-W3-0010 settings saved from the window's dialog reach that window (app half)", "[w7-app-dialogs][PLAN-W3-0010]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocument = Fixture.CreateDocument(u8"설정 문서"_s, 1);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.DocumentPage().CardList().Projection()->PreviewLineCount() != 1);
	bool bApplied = false;
	// 콜백은 창 프로시저 안에서 돈다 - 단언은 밖에서 한다.
	Fixture.OnRunSettings = [&bApplied](C_SETTINGS_DIALOG& _Dialog, HINSTANCE _hInstance, HWND _hOwner)
	{
		if (!_Dialog.Open(_hInstance, _hOwner)) { return; }
		::SendMessageW(_Dialog.Control(E_CONTROL::MultiSelection), BM_SETCHECK, BST_CHECKED, 0);
		::SetWindowTextW(_Dialog.Control(E_CONTROL::FontSize), L"15");
		::SetWindowTextW(_Dialog.Control(E_CONTROL::PreviewLines), L"1");
		bApplied = _Dialog.Apply();
	};

	command(Window, IDM_SETTINGS);

	REQUIRE(bApplied);
	CHECK(menu_checked(Window, IDM_MULTI_SELECTION));
	CHECK(Window.DocumentPage().MultiSelectionEnabled());
	CHECK(Window.DocumentPage().Editor().FontPointSize() == 15);
	CHECK(Window.DocumentPage().CardList().Projection()->PreviewLineCount() == 1);
}

// 대응 원본: tests/ui/test_document_navigator.py::test_trashed_document_is_hidden_and_can_be_restored
TEST_CASE("PLAN-W7-0024 trashing from the window's document list refills the window that showed it (app half)", "[w7-app-dialogs][PLAN-W7-0024][WTL-CAP-FI-018]")
{
	C_APP_FIXTURE Fixture;
	Fixture.CreateDocument(u8"첫 문서"_s, 1);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	command(Window, IDM_DOCUMENT_LIST);
	C_DOCUMENT_LIST_DIALOG& List = Window.DocumentList();
	REQUIRE(List.IsVisible());
	const auto Created = List.Navigator().CreateDocument(L"복구할 문서");
	REQUIRE(Created.bOk);
	const std::string sId = Created.Document.sId;
	REQUIRE(Fixture.WindowCount() == 2);
	CHECK(*Fixture.Window(1).DocumentId() == sId);
	CHECK_FALSE(List.IsVisible());

	REQUIRE(List.Navigator().TrashDocument(sId).bOk);

	CHECK(Fixture.Window(1).DocumentId() != std::optional<std::string>(sId));
	CHECK_FALSE(contains(List.Navigator().VisibleDocumentIds(), sId));
	List.Navigator().SetView(application::E_DOCUMENT_VIEW::Trashed);
	CHECK(contains(List.Navigator().VisibleDocumentIds(), sId));
	REQUIRE(List.Navigator().RestoreDocument(sId).bOk);
	List.Navigator().SetView(application::E_DOCUMENT_VIEW::Active);
	CHECK(contains(List.Navigator().VisibleDocumentIds(), sId));
}

// 대응 원본: 없음. 목록의 완전 삭제 명령이 앱의 확인 절차와 삭제 서비스에 이어지는 결선 시험이다.
// pytest node ID 는 존재하지 않는다.
TEST_CASE("purging from the window's document list needs the confirmations and deletes the cards", "[w7-app-dialogs]")
{
	C_APP_FIXTURE Fixture;
	const std::string sGone = Fixture.CreateDocument(u8"지울 문서"_s, 1);
	const std::string sCard = Fixture.CreateCard(sGone, u8"지울 본문"_s);
	// 카드 생성이 문서의 수정 시각을 올리므로 창이 남길 문서를 고르게 더 뒤의 시각을 준다.
	const std::string sKeep = Fixture.CreateDocument(u8"남길 문서"_s, 9'000'000'000'000'000LL);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(*Window.DocumentId() == sKeep);
	auto Gone = Fixture.Document(sGone);
	Gone.nTrashedAtUs = 1;
	REQUIRE(Fixture.App().Repositories().UpdateDocument(Gone) == storage::E_REPO_RESULT::Ok);

	command(Window, IDM_DOCUMENT_LIST);
	C_DOCUMENT_LIST_DIALOG& List = Window.DocumentList();
	// 집중 모드는 떠 있는 목록을 숨기고, 풀어도 다시 띄우지 않는다.
	command(Window, IDM_FOCUS_MODE);
	CHECK_FALSE(List.IsVisible());
	command(Window, IDM_FOCUS_MODE);
	CHECK_FALSE(List.IsVisible());
	command(Window, IDM_DOCUMENT_LIST);
	REQUIRE(List.IsVisible());

	C_DOCUMENT_NAVIGATOR& Navigator = List.Navigator();
	Navigator.SetView(application::E_DOCUMENT_VIEW::Trashed);
	REQUIRE(Navigator.VisibleDocumentIds() == std::vector<std::string>{ sGone });
	send_message(Navigator.ListHwnd(), LB_SETCURSEL, 0, 0);
	const HWND hPurge = Navigator.ControlHwnd(shell::IDC_NAVIGATOR_PURGE);
	domain::S_DOCUMENT Read;
	domain::S_CARD Card;

	REQUIRE(Navigator.InvokeButton(hPurge));
	CHECK(Fixture.App().Repositories().GetDocument(sGone, &Read) == storage::E_REPO_RESULT::Ok);

	Fixture.bDocumentConfirm = true;
	Fixture.DocumentInput = L"PURGE";
	send_message(Navigator.ListHwnd(), LB_SETCURSEL, 0, 0);
	REQUIRE(Navigator.InvokeButton(hPurge));

	CHECK(Fixture.App().Repositories().GetDocument(sGone, &Read) == storage::E_REPO_RESULT::NotFound);
	CHECK(Fixture.App().Repositories().GetCard(sCard, &Card) == storage::E_REPO_RESULT::NotFound);
	CHECK(Navigator.VisibleDocumentIds().empty());
	CHECK(Fixture.Messages.empty());
}

// 대응 원본: tests/ui/test_multiwindow.py::test_search_result_opens_card_in_document_owner_window
TEST_CASE("PLAN-W7-0052 a result activated in the search window opens in the owner window", "[w7-app-dialogs][PLAN-W7-0052]")
{
	C_APP_FIXTURE Fixture;
	const std::string sOwned = Fixture.CreateDocument(u8"검색 소유 문서"_s, 1);
	const std::string sEdited = Fixture.CreateCard(sOwned, u8"검색 전에 편집할 카드"_s);
	const std::string sResult = Fixture.CreateCard(sOwned, u8"소유 창에서만 열릴 검색 결과"_s);
	const std::string sOther = Fixture.CreateDocument(u8"검색 요청 문서"_s, 2);
	Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
	{
		domain::S_WORKSPACE_WINDOW Saved;
		REQUIRE(_Repositories.SaveWorkspaceWindow("window-0", { sOwned }, sOwned, &Saved) ==
			storage::E_REPO_RESULT::Ok);
		REQUIRE(_Repositories.SaveWorkspaceWindow("window-1", { sOther }, sOther, &Saved) ==
			storage::E_REPO_RESULT::Ok);
	});
	Fixture.Start();
	REQUIRE(Fixture.WindowCount() == 2);
	C_MAIN& Owner = Fixture.Window(0);
	C_MAIN& Requester = Fixture.Window(1);
	REQUIRE(Owner.OpenCard(sEdited));
	Fixture.Type(Owner, L"미저장 본문");
	REQUIRE(Owner.DocumentPage().HasDirtySession());

	command(Requester, IDM_GLOBAL_SEARCH);
	C_SEARCH_DIALOG& Search = Fixture.App().SearchDialog();
	REQUIRE(Search.IsVisible());
	Search.Search(L"소유 창에서만");
	Search.ActivateRow(0);

	CHECK_FALSE(Search.IsVisible());
	CHECK(editor_card(Fixture, Owner, sOwned) == sResult);
	CHECK(Fixture.Card(sEdited).sBody.find(u8"미저장 본문"_s) != std::string::npos);
	CHECK(Fixture.Fronted.back() == Owner.m_hWnd);
	CHECK(*Requester.DocumentId() == sOther);
	CHECK_FALSE(Requester.DocumentPage().HasSession());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_search_result_activation_hides_dialog_and_focuses_editor
TEST_CASE("PLAN-W5-0049 a result activated in the app hides the search window and focuses the editor (app half)", "[w7-app-dialogs][PLAN-W5-0049][WTL-CAP-FI-055]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocument = Fixture.CreateDocument(u8"검색 문서"_s, 1);
	const std::string sHit = Fixture.CreateCard(sDocument, u8"찾아갈 본문"_s);
	const std::string sLost = Fixture.CreateCard(sDocument, u8"사라질 본문"_s);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	command(Window, IDM_GLOBAL_SEARCH);
	C_SEARCH_DIALOG& Search = Fixture.App().SearchDialog();
	Search.Search(L"찾아갈");

	Search.ActivateRow(0);

	CHECK_FALSE(Search.IsVisible());
	CHECK(::GetFocus() == Window.DocumentPage().EditorHwnd());
	CHECK(editor_card(Fixture, Window, sDocument) == sHit);
	CHECK(Fixture.Messages.empty());

	// 검색한 뒤 삭제된 카드는 원본처럼 알린다.
	command(Window, IDM_GLOBAL_SEARCH);
	Search.Search(L"사라질");
	Fixture.Execute(u8"UPDATE cards SET deleted_at_us = 5 WHERE id = '"_s + sLost + "'");
	Search.ActivateRow(0);

	REQUIRE(Fixture.Messages.size() == 1);
	CHECK(Fixture.Messages[0].sTitle == L"카드 열기 실패");
	CHECK(Fixture.Messages[0].nIcon == static_cast<UINT>(MB_ICONERROR));
	CHECK(editor_card(Fixture, Window, sDocument) == sHit);
}

// 대응 원본: 없음. 저장된 편집면 설정이 새 페이지에 먹는 것과 줄 바꿈 메뉴(원본 실측: 새 페이지는
// 메뉴 체크와 무관하게 줄 바꿈이 켜진다)를 보는 결선 시험이다. pytest node ID 는 존재하지 않는다.
TEST_CASE("saved editor settings apply to later pages and the wrap menu changes only the current page", "[w7-app-dialogs]")
{
	C_APP_FIXTURE Fixture;
	const std::string sFirst = Fixture.CreateDocument(u8"첫 문서"_s, 2);
	const std::string sSecond = Fixture.CreateDocument(u8"둘째 문서"_s, 1);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(*Window.DocumentId() == sFirst);
	const float fLineHeight = Window.DocumentPage().Editor().LineHeightDip();
	bool bApplied = false;
	Fixture.OnRunSettings = [&bApplied](C_SETTINGS_DIALOG& _Dialog, HINSTANCE _hInstance, HWND _hOwner)
	{
		if (!_Dialog.Open(_hInstance, _hOwner)) { return; }
		::SetWindowTextW(_Dialog.Control(E_CONTROL::LineSpacing), L"1.5");
		bApplied = _Dialog.Apply();
	};
	command(Window, IDM_SETTINGS);
	REQUIRE(bApplied);
	CHECK(Window.DocumentPage().Editor().LineHeightDip() > fLineHeight * 1.4f);

	REQUIRE(Window.DocumentPage().Editor().Wrap());
	REQUIRE(menu_checked(Window, IDM_EDITOR_WRAP));
	command(Window, IDM_EDITOR_WRAP);
	CHECK_FALSE(menu_checked(Window, IDM_EDITOR_WRAP));
	CHECK_FALSE(Window.DocumentPage().Editor().Wrap());
	REQUIRE(Fixture.App().OpenDocument(Window.Token(), sSecond));
	CHECK(Window.DocumentPage().Editor().Wrap());
	CHECK_FALSE(menu_checked(Window, IDM_EDITOR_WRAP));

	REQUIRE(Fixture.App().CreateMainWindow());
	C_MAIN& Later = Fixture.Window(1);
	CHECK(Later.DocumentPage().Editor().LineHeightDip() > fLineHeight * 1.4f);
}
