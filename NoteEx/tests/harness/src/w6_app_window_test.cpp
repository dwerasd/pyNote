#include <catch_amalgamated.hpp>

#include "pynote/harness/app_fixture.h"

#include "Resource.h"
#include "pynote/core/application/workspace_state.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/win32_harness.h"

#include <functional>
#include <set>
#include <string>
#include <vector>

// 원본 tests/ui/test_multiwindow.py 의 W6·W7 행 가운데 편집기·이력 보기·새 대화상자 없이 앱
// 객체만으로 볼 수 있는 것이다. 문서 목록과 검색 대화상자가 부를 진입점을 직접 부른다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::send_message;
	using pynote::harness::literals::operator""_s;

	constexpr wchar_t EDITED[] = L"미저장 본문";
	const std::string EDITED_UTF8 = u8"미저장 본문"_s;

	// 창마다 문서 하나와 카드 한 장을 갖게 띄운다. 창 순서 = 인자 순서.
	struct S_WINDOW_SEED
	{
		std::string sDocumentId;
		std::string sCardId;
	};

	std::vector<S_WINDOW_SEED> start_windows(C_APP_FIXTURE& _Fixture, std::size_t _nCount)
	{
		std::vector<S_WINDOW_SEED> Seeds;
		for (std::size_t i = 0; i < _nCount; ++i)
		{
			S_WINDOW_SEED Seed;
			Seed.sDocumentId = _Fixture.CreateDocument(u8"문서 "_s + std::to_string(i), 1);
			Seed.sCardId = _Fixture.CreateCard(Seed.sDocumentId, u8"확정 본문"_s);
			Seeds.push_back(Seed);
		}
		_Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
		{
			for (std::size_t i = 0; i < Seeds.size(); ++i)
			{
				domain::S_WORKSPACE_WINDOW Saved;
				REQUIRE(_Repositories.SaveWorkspaceWindow("window-" + std::to_string(i),
					{ Seeds[i].sDocumentId }, Seeds[i].sDocumentId, &Saved) == storage::E_REPO_RESULT::Ok);
			}
		});
		_Fixture.Start();
		REQUIRE(_Fixture.WindowCount() == _nCount);
		for (std::size_t i = 0; i < _nCount; ++i)
		{
			REQUIRE(*_Fixture.Window(i).DocumentId() == Seeds[i].sDocumentId);
		}
		return(Seeds);
	}

	// 카드를 열어 저장하지 않은 글자를 넣는다. 초안은 아직 디스크에 없다.
	void make_dirty(C_APP_FIXTURE& _Fixture, C_MAIN& _Window, const S_WINDOW_SEED& _Seed)
	{
		REQUIRE(_Window.OpenCard(_Seed.sCardId));
		_Fixture.Type(_Window, EDITED);
		REQUIRE(_Window.DocumentPage().HasDirtySession());
		REQUIRE(_Fixture.Drafts(_Seed.sDocumentId).empty());
	}

	bool draft_is_stored(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
	{
		const auto Drafts = _Fixture.Drafts(_sDocumentId);
		return(Drafts.size() == 1 && Drafts[0].sDraftText.find(EDITED_UTF8) != std::string::npos);
	}

	void deny_draft_write(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
	{
		_Fixture.Execute(u8"CREATE TRIGGER deny_draft BEFORE INSERT ON drafts WHEN NEW.document_id = '"_s +
			_sDocumentId + u8"' BEGIN SELECT RAISE(ABORT, 'injected draft write'); END"_s);
	}

	void deny_card_save(C_APP_FIXTURE& _Fixture)
	{
		_Fixture.Execute(u8"CREATE TRIGGER deny_save BEFORE UPDATE OF body ON cards "
			u8"BEGIN SELECT RAISE(ABORT, 'injected save'); END"_s);
	}

	enum class E_REMOVAL { Archive, Trash };

	// 문서 목록의 보관·휴지통 명령 대신 시험이 그 순서(사전 점검, 저장, 발행)를 직접 밟는다.
	// 명령 자체가 점검 결과를 따르는지와 저장을 발행보다 먼저 하는지는 이 시험이 보지 않는다.
	bool remove_document(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId, E_REMOVAL _eRemoval)
	{
		if (!_Fixture.App().DestructivePreflight(_sDocumentId)) { return(false); }
		auto Document = _Fixture.Document(_sDocumentId);
		(_eRemoval == E_REMOVAL::Archive ? Document.nArchivedAtUs : Document.nTrashedAtUs) = 100;
		REQUIRE(_Fixture.App().Repositories().UpdateDocument(Document) == storage::E_REPO_RESULT::Ok);
		return(_Fixture.App().PublishDocumentChange(_sDocumentId));
	}

	void trash_without_publish(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
	{
		auto Document = _Fixture.Document(_sDocumentId);
		Document.nTrashedAtUs = 1;
		REQUIRE(_Fixture.App().Repositories().UpdateDocument(Document) == storage::E_REPO_RESULT::Ok);
	}

	void purge_document(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
	{
		_Fixture.PurgeDocument(_sDocumentId);
		REQUIRE(_Fixture.App().PublishDocumentChange(_sDocumentId));
	}

	bool document_exists(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
	{
		domain::S_DOCUMENT Document;
		return(_Fixture.App().Repositories().GetDocument(_sDocumentId, &Document) == storage::E_REPO_RESULT::Ok);
	}

	std::set<std::string> document_ids(C_APP_FIXTURE& _Fixture)
	{
		std::vector<domain::S_DOCUMENT> Documents;
		REQUIRE(_Fixture.App().Repositories().ListDocuments(&Documents) == storage::E_REPO_RESULT::Ok);
		std::set<std::string> Result;
		for (const auto& Document : Documents) { Result.insert(Document.sId); }
		return(Result);
	}

	application::S_DOCUMENT_UI_STATE ui_state(
		C_APP_FIXTURE& _Fixture, C_MAIN& _Window, const std::string& _sDocumentId)
	{
		application::C_WORKSPACE_STATE_STORE Store(
			_Fixture.App().Database(), _Fixture.App().Repositories(), _Window.WorkspaceId());
		application::S_DOCUMENT_UI_STATE State;
		REQUIRE(Store.LoadDocumentUiState(_sDocumentId, &State) == storage::E_REPO_RESULT::Ok);
		return(State);
	}

	// 소유 창(0)의 문서를 요청 창(1)이 여는 세 경로가 같은 것을 지켜야 한다.
	void check_activation_protects(const std::function<bool(C_APP_FIXTURE&, const std::string&)>& _Open)
	{
		C_APP_FIXTURE Fixture;
		const auto Seeds = start_windows(Fixture, 2);
		make_dirty(Fixture, Fixture.Window(1), Seeds[1]);
		Fixture.Fronted.clear();
		bool bProtectedBeforeActivation = false;
		Fixture.OnBringToFront = [&](HWND)
		{
			bProtectedBeforeActivation = draft_is_stored(Fixture, Seeds[1].sDocumentId);
		};

		REQUIRE(_Open(Fixture, Seeds[0].sDocumentId));

		CHECK(Fixture.Fronted == std::vector<HWND>{ Fixture.Window(0).m_hWnd });
		CHECK(bProtectedBeforeActivation);
		CHECK(Fixture.WindowCount() == 2);
		CHECK(*Fixture.Window(1).DocumentId() == Seeds[1].sDocumentId);
		CHECK(Fixture.nLeaveAsks == 0);
	}

	void check_dirty_preflight(E_REMOVAL _eRemoval)
	{
		C_APP_FIXTURE Fixture;
		const auto Seeds = start_windows(Fixture, 2);
		const std::string& sDocument = Seeds[0].sDocumentId;
		C_MAIN& Owner = Fixture.Window(0);
		make_dirty(Fixture, Owner, Seeds[0]);
		deny_card_save(Fixture);

		Fixture.LeaveChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Cancel;
		CHECK_FALSE(remove_document(Fixture, sDocument, _eRemoval));
		CHECK(Fixture.nLeaveAsks == 1);
		CHECK(*Owner.DocumentId() == sDocument);
		// 거부한 점검은 편집 중인 글을 버리지 않고 초안으로 보호해 둔다.
		CHECK(Owner.DocumentPage().HasDirtySession());
		CHECK(draft_is_stored(Fixture, sDocument));
		const std::wstring sStatus = C_APP_FIXTURE::StatusText(Owner);
		CHECK(sStatus.find(L"모든 변경 저장됨") == std::wstring::npos);
		CHECK(sStatus.find(L"저장 실패") != std::wstring::npos);

		Fixture.LeaveChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Discard;
		CHECK(remove_document(Fixture, sDocument, _eRemoval));
		CHECK(Owner.DocumentId().has_value());
		CHECK(*Owner.DocumentId() != sDocument);
		CHECK(*Fixture.Window(1).DocumentId() == Seeds[1].sDocumentId);
		// 버리기를 고르면 그 문서의 초안도 남지 않는다.
		CHECK(Fixture.Drafts(sDocument).empty());
	}

	void check_auto_save_before_broadcast(E_REMOVAL _eRemoval)
	{
		C_APP_FIXTURE Fixture;
		const auto Seeds = start_windows(Fixture, 2);
		C_MAIN& Owner = Fixture.Window(0);
		make_dirty(Fixture, Owner, Seeds[0]);
		const std::size_t nRevisions = Fixture.RevisionCount(Seeds[0].sCardId);

		REQUIRE(remove_document(Fixture, Seeds[0].sDocumentId, _eRemoval));

		CHECK(Fixture.nLeaveAsks == 0);
		CHECK(Fixture.Card(Seeds[0].sCardId).sBody.find(EDITED_UTF8) != std::string::npos);
		CHECK(Fixture.RevisionCount(Seeds[0].sCardId) == nRevisions + 1);
		// 저장이 끝났으므로 초안은 남지 않는다.
		CHECK(Fixture.Drafts(Seeds[0].sDocumentId).empty());
		CHECK(*Owner.DocumentId() != Seeds[0].sDocumentId);
		CHECK(*Fixture.Window(1).DocumentId() == Seeds[1].sDocumentId);
	}

	void check_removal_saves_ui_state(E_REMOVAL _eRemoval)
	{
		C_APP_FIXTURE Fixture;
		const auto Seeds = start_windows(Fixture, 2);
		C_MAIN& Owner = Fixture.Window(0);
		REQUIRE(Owner.OpenCard(Seeds[0].sCardId));
		const HWND hEditor = Owner.DocumentPage().EditorHwnd();
		send_message(hEditor, WM_KEYDOWN, VK_HOME, 0);
		for (int i = 0; i < 3; ++i) { send_message(hEditor, WM_KEYDOWN, VK_RIGHT, 0); }

		REQUIRE(remove_document(Fixture, Seeds[0].sDocumentId, _eRemoval));

		REQUIRE(*Owner.DocumentId() != Seeds[0].sDocumentId);
		const auto State = ui_state(Fixture, Owner, Seeds[0].sDocumentId);
		CHECK(State.sSelectedCardId == Seeds[0].sCardId);
		CHECK(State.sEditorCardId == Seeds[0].sCardId);
		CHECK(State.nEditorCursorQchar == 3);
	}
}

// 대응 원본: tests/ui/test_multiwindow.py::test_create_window_protects_live_windows_before_creation
TEST_CASE("PLAN-W6-0080 creating a window protects the live windows first", "[W6-app][PLAN-W6-0080]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 1);
	make_dirty(Fixture, Fixture.Window(0), Seeds[0]);
	// 초안 기록과 새 창 기록 가운데 무엇이 먼저 써졌는지 DB 가 직접 적는다.
	Fixture.Execute(u8"CREATE TABLE injected_order(seq INTEGER PRIMARY KEY, what TEXT NOT NULL)"_s);
	Fixture.Execute(u8"CREATE TRIGGER order_draft AFTER INSERT ON drafts "
		u8"BEGIN INSERT INTO injected_order(what) VALUES ('draft'); END"_s);
	Fixture.Execute(u8"CREATE TRIGGER order_window AFTER INSERT ON workspace_windows "
		u8"BEGIN INSERT INTO injected_order(what) VALUES ('window'); END"_s);

	REQUIRE(Fixture.App().CreateMainWindow());

	CHECK(Fixture.WindowCount() == 2);
	CHECK(draft_is_stored(Fixture, Seeds[0].sDocumentId));
	// 첫 기록이 초안이 아니거나 창 기록이 없으면 CHECK 제약이 실패한다.
	CHECK_NOTHROW(Fixture.Execute(u8"CREATE TABLE injected_verdict(first TEXT CHECK (first = 'draft'), "
		u8"windows INTEGER CHECK (windows >= 1))"_s));
	CHECK_NOTHROW(Fixture.Execute(u8"INSERT INTO injected_verdict SELECT "
		u8"(SELECT what FROM injected_order ORDER BY seq LIMIT 1), "
		u8"(SELECT count(*) FROM injected_order WHERE what = 'window')"_s));
	CHECK(Fixture.nLeaveAsks == 0);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_existing_window_activation_paths_protect_all_live_windows[open_document]
TEST_CASE("PLAN-W6-0081 opening an owned document protects every live window before activation", "[W6-app][PLAN-W6-0081]")
{
	check_activation_protects([](C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
		{ return(_Fixture.App().OpenDocument(_Fixture.Window(1).Token(), _sDocumentId)); });
}

// 대응 원본: tests/ui/test_multiwindow.py::test_existing_window_activation_paths_protect_all_live_windows[open_document_in_new_window]
TEST_CASE("PLAN-W6-0082 opening an owned document in a new window protects every live window before activation", "[W6-app][PLAN-W6-0082]")
{
	check_activation_protects([](C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
		{ return(_Fixture.App().OpenDocumentInNewWindow(_sDocumentId)); });
}

// 대응 원본: tests/ui/test_multiwindow.py::test_existing_window_activation_paths_protect_all_live_windows[open_search_result]
TEST_CASE("PLAN-W6-0083 opening a search result protects every live window before activation", "[W6-app][PLAN-W6-0083]")
{
	check_activation_protects([](C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
		{ return(_Fixture.App().OpenSearchResult(_Fixture.Window(0).Token(), _sDocumentId, std::nullopt)); });
}

// 대응 원본: tests/ui/test_multiwindow.py::test_create_window_continues_when_quiet_protection_raises
// 원본은 보호가 예외를 던진다. 여기는 초안 쓰기를 실패시켜 보호가 거짓을 돌려주게 한다 - 보호 중
// 예외를 낼 대역 자리가 없어 protect_windows_quietly 의 catch 갈래는 들어가지 않는다.
TEST_CASE("PLAN-W6-0084 a failed quiet protection never blocks a new window", "[W6-app][PLAN-W6-0084][WTL-CAP-PL-010]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 2);
	make_dirty(Fixture, Fixture.Window(0), Seeds[0]);
	// 둘째 창으로 옮기면 첫 창이 비활성화되며 초안을 쓴다 - 그 쓰기부터 실패시킨다.
	deny_draft_write(Fixture, Seeds[0].sDocumentId);
	make_dirty(Fixture, Fixture.Window(1), Seeds[1]);
	const std::size_t nRevisions = Fixture.RevisionCount(Seeds[0].sCardId);

	REQUIRE(Fixture.App().CreateMainWindow());

	CHECK(Fixture.WindowCount() == 3);
	CHECK(Fixture.Drafts(Seeds[0].sDocumentId).empty());
	CHECK(draft_is_stored(Fixture, Seeds[1].sDocumentId));
	CHECK(Fixture.RevisionCount(Seeds[0].sCardId) == nRevisions);
	CHECK(Fixture.Window(0).DocumentPage().HasDirtySession());
	CHECK(Fixture.nLeaveAsks == 0);
	CHECK(Fixture.Messages.empty());
}

// 대응 원본: tests/ui/test_multiwindow.py::test_existing_window_activation_continues_when_page_protection_raises
// PLAN-W6-0084 와 같이 예외가 아니라 실패한 쓰기로 본다.
TEST_CASE("PLAN-W6-0085 a failed quiet protection never blocks activating the owner window", "[W6-app][PLAN-W6-0085]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 2);
	make_dirty(Fixture, Fixture.Window(1), Seeds[1]);
	const std::size_t nRevisions = Fixture.RevisionCount(Seeds[1].sCardId);
	deny_draft_write(Fixture, Seeds[1].sDocumentId);
	Fixture.Fronted.clear();

	REQUIRE(Fixture.App().OpenDocument(Fixture.Window(1).Token(), Seeds[0].sDocumentId));

	CHECK(Fixture.Fronted == std::vector<HWND>{ Fixture.Window(0).m_hWnd });
	CHECK(Fixture.RevisionCount(Seeds[1].sCardId) == nRevisions);
	CHECK(Fixture.Window(1).DocumentPage().HasDirtySession());
	CHECK(Fixture.nLeaveAsks == 0);
	CHECK(Fixture.Messages.empty());
}

// 대응 원본: tests/ui/test_multiwindow.py::test_dialog_stays_open_when_leave_gate_refuses_document_switch
// PLAN-W6-0086 의 앱 쪽 절반이다.대화상자가 열린 채 남는지는 문서 목록 대화상자가 있어야 본다.
TEST_CASE("a refused leave gate keeps the current document in the window", "[W6-app]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 1);
	const std::string sOther = Fixture.CreateDocument(u8"전환 대상"_s, 1);
	C_MAIN& Window = Fixture.Window(0);
	make_dirty(Fixture, Window, Seeds[0]);
	deny_card_save(Fixture);

	CHECK_FALSE(Fixture.App().OpenDocument(Window.Token(), sOther));
	CHECK(Fixture.nLeaveAsks == 1);
	CHECK(*Window.DocumentId() == Seeds[0].sDocumentId);
	CHECK(Window.DocumentPage().HasDirtySession());

	Fixture.LeaveChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Discard;
	CHECK(Fixture.App().OpenDocument(Window.Token(), sOther));
	CHECK(*Window.DocumentId() == sOther);
}

// 아래 앱 쪽 절반 행들은 문서 목록의 보관·휴지통 명령을 remove_document 가 대신한다. 시험이 보는
// 것은 앱 객체의 사전 점검(저장·질문·거부)과 발행이 일으키는 창 갱신이다.
// 대응 원본: tests/ui/test_multiwindow.py::test_other_window_document_change_honors_dirty_preflight_and_broadcasts[archive]
// 점검 거부 뒤 보관 표시를 쓰지 않는 것은 시험의 remove_document 다.
TEST_CASE("PLAN-W6-0087 archiving a document open elsewhere honors its dirty preflight (app half)", "[W6-app][PLAN-W6-0087][WTL-CAP-FI-047][WTL-CAP-PL-011]")
{
	check_dirty_preflight(E_REMOVAL::Archive);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_other_window_document_change_honors_dirty_preflight_and_broadcasts[trash]
// 점검 거부 뒤 휴지통 표시를 쓰지 않는 것은 시험의 remove_document 다.
TEST_CASE("PLAN-W6-0088 trashing a document open elsewhere honors its dirty preflight (app half)", "[W6-app][PLAN-W6-0088][WTL-CAP-FI-048]")
{
	check_dirty_preflight(E_REMOVAL::Trash);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_other_window_document_change_auto_saves_owner_before_broadcast[archive]
// 저장 뒤 보관 표시를 쓰고 발행하는 순서는 시험의 remove_document 가 정한다.
TEST_CASE("PLAN-W6-0089 archiving a document open elsewhere saves the owner before the broadcast (app half)", "[W6-app][PLAN-W6-0089]")
{
	check_auto_save_before_broadcast(E_REMOVAL::Archive);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_other_window_document_change_auto_saves_owner_before_broadcast[trash]
// 저장 뒤 휴지통 표시를 쓰고 발행하는 순서는 시험의 remove_document 가 정한다.
TEST_CASE("PLAN-W6-0090 trashing a document open elsewhere saves the owner before the broadcast (app half)", "[W6-app][PLAN-W6-0090]")
{
	check_auto_save_before_broadcast(E_REMOVAL::Trash);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_other_window_trash_refills_owner_with_most_recent_document
// 휴지통 표시와 발행은 시험의 remove_document 가 한다.
TEST_CASE("PLAN-W6-0091 trashing a document refills its owner with the most recent unowned document (app half)", "[W6-app][PLAN-W6-0091]")
{
	C_APP_FIXTURE Fixture;
	const std::string sTarget = Fixture.CreateDocument(u8"휴지통 대상"_s, 30);
	const std::string sOlder = Fixture.CreateDocument(u8"더 오래된 문서"_s, 5);
	const std::string sRecent = Fixture.CreateDocument(u8"최근 문서"_s, 20);
	const std::string sRequester = Fixture.CreateDocument(u8"요청 창 문서"_s, 25);
	Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
	{
		domain::S_WORKSPACE_WINDOW Saved;
		REQUIRE(_Repositories.SaveWorkspaceWindow(
			"trash-owner", { sTarget }, sTarget, &Saved) == storage::E_REPO_RESULT::Ok);
		REQUIRE(_Repositories.SaveWorkspaceWindow(
			"trash-requester", { sRequester }, sRequester, &Saved) == storage::E_REPO_RESULT::Ok);
	});
	Fixture.Start();
	REQUIRE(Fixture.WindowCount() == 2);
	REQUIRE(*Fixture.Window(0).DocumentId() == sTarget);

	REQUIRE(remove_document(Fixture, sTarget, E_REMOVAL::Trash));

	// 더 최근이어도 다른 창이 가진 문서는 고르지 않는다.
	CHECK(*Fixture.Window(0).DocumentId() == sRecent);
	CHECK(*Fixture.Window(1).DocumentId() == sRequester);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_broadcast_removal_saves_latest_document_ui_state[archive]
// 보관 표시와 발행은 시험의 remove_document 가 한다.
TEST_CASE("PLAN-W6-0092 archiving saves the latest document UI state of the owner (app half)", "[W6-app][PLAN-W6-0092]")
{
	check_removal_saves_ui_state(E_REMOVAL::Archive);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_broadcast_removal_saves_latest_document_ui_state[trash]
// 휴지통 표시와 발행은 시험의 remove_document 가 한다.
TEST_CASE("PLAN-W6-0093 trashing saves the latest document UI state of the owner (app half)", "[W6-app][PLAN-W6-0093]")
{
	check_removal_saves_ui_state(E_REMOVAL::Trash);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_other_window_purge_honors_dirty_preflight_and_broadcasts
// 영구 삭제 명령은 시험이 대신한다 - 점검이 거부하면 지우지 않고, 승인하면 지우고 발행한다.
TEST_CASE("PLAN-W6-0094 purging a document open elsewhere honors its dirty preflight (app half)", "[W6-app][PLAN-W6-0094]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 2);
	C_MAIN& Owner = Fixture.Window(0);
	make_dirty(Fixture, Owner, Seeds[0]);
	trash_without_publish(Fixture, Seeds[0].sDocumentId);
	deny_card_save(Fixture);

	CHECK_FALSE(Fixture.App().DestructivePreflight(Seeds[0].sDocumentId));
	CHECK(Fixture.nLeaveAsks == 1);
	CHECK(*Owner.DocumentId() == Seeds[0].sDocumentId);
	CHECK(Owner.DocumentPage().HasDirtySession());
	CHECK(draft_is_stored(Fixture, Seeds[0].sDocumentId));

	Fixture.LeaveChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Discard;
	REQUIRE(Fixture.App().DestructivePreflight(Seeds[0].sDocumentId));
	purge_document(Fixture, Seeds[0].sDocumentId);
	CHECK_FALSE(document_exists(Fixture, Seeds[0].sDocumentId));
	CHECK(Owner.DocumentId().has_value());
	CHECK(*Owner.DocumentId() != Seeds[0].sDocumentId);
	CHECK(*Fixture.Window(1).DocumentId() == Seeds[1].sDocumentId);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_other_window_purge_auto_saves_owner_before_physical_delete
// 점검 다음에 지우는 순서와 영구 삭제·발행은 시험이 직접 한다.
TEST_CASE("PLAN-W6-0095 purging a document open elsewhere saves the owner before the physical delete (app half)", "[W6-app][PLAN-W6-0095]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 2);
	C_MAIN& Owner = Fixture.Window(0);
	make_dirty(Fixture, Owner, Seeds[0]);
	const std::size_t nRevisions = Fixture.RevisionCount(Seeds[0].sCardId);
	trash_without_publish(Fixture, Seeds[0].sDocumentId);

	REQUIRE(Fixture.App().DestructivePreflight(Seeds[0].sDocumentId));
	CHECK(Fixture.Card(Seeds[0].sCardId).sBody.find(EDITED_UTF8) != std::string::npos);
	CHECK(Fixture.RevisionCount(Seeds[0].sCardId) == nRevisions + 1);
	CHECK(Fixture.nLeaveAsks == 0);

	purge_document(Fixture, Seeds[0].sDocumentId);
	CHECK_FALSE(document_exists(Fixture, Seeds[0].sDocumentId));
	domain::S_CARD Card;
	CHECK(Fixture.App().Repositories().GetCard(Seeds[0].sCardId, &Card) != storage::E_REPO_RESULT::Ok);
	CHECK(*Owner.DocumentId() != Seeds[0].sDocumentId);
	CHECK(Fixture.Messages.empty());
}

// 대응 원본: tests/ui/test_multiwindow.py::test_new_document_action_opens_created_document_in_new_window
TEST_CASE("PLAN-W7-0050 the new document command opens the created document in a new window", "[W7-app][PLAN-W7-0050][WTL-CAP-FI-017]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 1);
	const auto Before = document_ids(Fixture);

	send_message(Fixture.Window(0).m_hWnd, WM_COMMAND, MAKEWPARAM(IDM_NEW_DOCUMENT, 0), 0);

	REQUIRE(Fixture.WindowCount() == 2);
	auto After = document_ids(Fixture);
	CHECK(After.size() == Before.size() + 1);
	CHECK(*Fixture.Window(0).DocumentId() == Seeds[0].sDocumentId);
	const std::string sCreated = *Fixture.Window(1).DocumentId();
	CHECK_FALSE(Before.contains(sCreated));
	CHECK(After.contains(sCreated));
}

// 대응 원본: tests/ui/test_multiwindow.py::test_dialog_new_window_open_rejects_archived_document_without_window
// PLAN-W7-0051 의 앱 쪽 절반이다.대화상자가 열린 채 남는지는 문서 목록 대화상자가 있어야 본다.
TEST_CASE("an archived or trashed document never opens a new window", "[W7-app]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 1);
	const std::string sArchived = Fixture.CreateDocument(u8"보관 문서"_s, 1);
	const std::string sTrashed = Fixture.CreateDocument(u8"휴지통 문서"_s, 1);
	REQUIRE(remove_document(Fixture, sArchived, E_REMOVAL::Archive));
	REQUIRE(remove_document(Fixture, sTrashed, E_REMOVAL::Trash));
	const auto Before = document_ids(Fixture);

	CHECK_FALSE(Fixture.App().OpenDocumentInNewWindow(sArchived));
	CHECK_FALSE(Fixture.App().OpenDocumentInNewWindow(sTrashed));
	CHECK_FALSE(Fixture.App().OpenDocumentInNewWindow("missing"));

	CHECK(Fixture.WindowCount() == 1);
	CHECK(document_ids(Fixture) == Before);
	CHECK(*Fixture.Window(0).DocumentId() == Seeds[0].sDocumentId);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_search_result_opens_card_in_document_owner_window
// 앱 쪽 절반이다. 검색어 입력과 결과 활성화 대신 시험이 문서·카드 id 를 OpenSearchResult 에 직접 넘긴다.
TEST_CASE("PLAN-W7-0052 a search result opens its card in the window that owns the document (app half)", "[W7-app][PLAN-W7-0052]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 2);
	const std::string sResultCard = Fixture.CreateCard(Seeds[0].sDocumentId, u8"소유 창에서만 열릴 검색 결과"_s);
	C_MAIN& Owner = Fixture.Window(0);
	C_MAIN& Requester = Fixture.Window(1);
	REQUIRE(Owner.DocumentPage().Refresh());
	make_dirty(Fixture, Owner, Seeds[0]);
	const std::size_t nRevisions = Fixture.RevisionCount(Seeds[0].sCardId);

	REQUIRE(Fixture.App().OpenSearchResult(Requester.Token(), Seeds[0].sDocumentId, sResultCard));

	REQUIRE(Owner.PersistState());
	CHECK(ui_state(Fixture, Owner, Seeds[0].sDocumentId).sEditorCardId == sResultCard);
	CHECK(Fixture.Card(Seeds[0].sCardId).sBody.find(EDITED_UTF8) != std::string::npos);
	CHECK(Fixture.RevisionCount(Seeds[0].sCardId) == nRevisions + 1);
	CHECK(Fixture.nLeaveAsks == 0);
	CHECK_FALSE(Requester.DocumentPage().HasSession());
	CHECK(*Requester.DocumentId() == Seeds[1].sDocumentId);
	CHECK_FALSE(Requester.OpenCard(sResultCard));
	CHECK(Fixture.Fronted.back() == Owner.m_hWnd);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_general_active_document_refresh_resets_selection_without_tracking_created_card
TEST_CASE("PLAN-W7-0075 a general refresh clears the selection and does not follow the created card", "[W7-app][PLAN-W7-0075]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocument = Fixture.CreateDocument(u8"일반 refresh"_s, 1);
	std::vector<std::string> Cards;
	for (int i = 0; i < 24; ++i)
	{
		Cards.push_back(Fixture.CreateCard(sDocument, u8"일반 통지 카드 "_s + std::to_string(i)));
	}
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	Window.DocumentPage().SetSortMode(domain::E_CARD_LIST_SORT_MODE::Capture);
	REQUIRE(Window.OpenCard(Cards[12]));
	REQUIRE(Window.PersistState());
	const auto Before = ui_state(Fixture, Window, sDocument);
	REQUIRE(Before.sSelectedCardId == Cards[12]);
	REQUIRE(Before.sEditorCardId == Cards[12]);
	REQUIRE(Before.nListScrollPosition > 0);
	const std::string sCreated = Fixture.CreateCard(sDocument, u8"일반 경로로 추가된 최신 카드"_s);

	REQUIRE(Fixture.App().PublishDocumentChange(sDocument));

	REQUIRE(Window.PersistState());
	const auto After = ui_state(Fixture, Window, sDocument);
	CHECK_FALSE(After.sSelectedCardId.has_value());
	CHECK(After.nListScrollPosition == Before.nListScrollPosition);
	CHECK(After.sEditorCardId == Before.sEditorCardId);
	CHECK(After.sEditorCardId != sCreated);
	CHECK_FALSE(Window.DocumentPage().IsHistoryVisible());
	// 만든 카드가 목록에는 있다.
	CHECK(Window.OpenCard(sCreated));
}
