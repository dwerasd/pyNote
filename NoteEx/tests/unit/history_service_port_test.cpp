#include "backup_test_support.h"

#include "pynote/core/application/draft_coordinator.h"
#include "pynote/core/application/history_service.h"
#include "pynote/core/application/save_coordinator.h"
#include "pynote/core/domain/diffing.h"
#include "pynote/core/domain/events.h"
#include "pynote/core/text/json_value.h"

#include <process.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 파이썬 원본 tests/integration/test_history_service.py 의 시험 이식이다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain      = pynote::core::domain;
	namespace storage     = pynote::core::storage;
	namespace text        = pynote::core::text;

	using backup_support::C_TEMP_TREE;
	using backup_support::u8s;

	class C_FIXTURE
	{
	public:
		explicit C_FIXTURE(const std::string& _sName)
			: m_Tree(_sName + "_" + std::to_string(::_getpid()))
			, m_sPath(m_Tree.Child("pynote-test.sqlite3"))
			, m_Repositories(m_Database)
		{
			REQUIRE(m_Database.Open(m_sPath));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, m_sPath);
			REQUIRE(Runner.Run(m_Database) == storage::E_MIGRATE_RESULT::Ok);
		}

		storage::C_DATABASE&     Db() { return(m_Database); }
		storage::C_REPOSITORIES& Repo() { return(m_Repositories); }

	private:
		C_TEMP_TREE             m_Tree;
		std::string             m_sPath;
		storage::C_DATABASE     m_Database;
		storage::C_REPOSITORIES m_Repositories;
	};

	// 원본 _ids - 첫 값이 "<접두>-1" 이다.
	std::function<std::string()> sequential_ids(const std::string& _sPrefix)
	{
		auto pNumber = std::make_shared<int>(0);
		return([pNumber, _sPrefix]() { return(_sPrefix + "-" + std::to_string(++(*pNumber))); });
	}

	std::function<std::int64_t()> fixed_clock(std::int64_t _nValue)
	{
		return([_nValue]() { return(_nValue); });
	}

	// 원본 _create_card.
	domain::S_CARD create_history_card(C_FIXTURE& _Fixture)
	{
		domain::S_DOCUMENT Document;
		Document.sId          = "document-history";
		Document.sTitle       = u8s(u8"이력 테스트");
		Document.nCreatedAtUs = 1000;
		Document.nUpdatedAtUs = 1000;
		REQUIRE(_Fixture.Repo().CreateDocument(Document) == storage::E_REPO_RESULT::Ok);

		domain::S_NEW_CAPTURE_OPERATION Operation;
		Operation.sId          = "operation-history";
		Operation.sDocumentId  = "document-history";
		Operation.eSource      = domain::E_CAPTURE_OPERATION_SOURCE::Typing;
		Operation.eSplitPolicy = domain::E_SPLIT_POLICY::Keep;
		Operation.nCreatedAtUs = 2000;

		domain::S_NEW_CARD Card;
		Card.sId             = "card-history";
		Card.sRevisionId     = "revision-initial";
		Card.sEventId        = "event-initial";
		Card.nPositionKey    = 1024;
		Card.sBody           = u8s(u8"첫 본문");
		Card.eCardSource     = domain::E_CARD_SOURCE::Typing;
		Card.eEventSource    = domain::E_EVENT_SOURCE::Typing;
		Card.eRevisionSource = domain::E_REVISION_SOURCE::Edit;
		Card.nCreatedAtUs    = 2000;

		std::vector<domain::S_CARD> Cards;
		REQUIRE(_Fixture.Repo().CreateCards(Operation, { Card }, &Cards) == storage::E_REPO_RESULT::Ok);
		return(Cards.front());
	}

	// 원본 _save_body.
	domain::S_CARD save_body(C_FIXTURE& _Fixture, const domain::S_CARD& _Card, const std::string& _sBody)
	{
		application::C_REPOSITORY_DRAFT_STORE Store(_Fixture.Db(), _Fixture.Repo());
		const std::string sDraftId = "draft-" + _sBody;
		application::C_DRAFT_COORDINATOR Drafts(
			Store, 2000, fixed_clock(3000), fixed_clock(0), fixed_clock(0),
			[sDraftId]() { return(sDraftId); });
		application::C_SAVE_COORDINATOR Save(
			_Fixture.Db(), _Fixture.Repo(), Drafts, fixed_clock(4000), sequential_ids("save-" + _sBody));

		const auto Opened = Drafts.OpenCard(_Card);
		REQUIRE(Opened.Session.has_value());
		REQUIRE(Drafts.UpdateSession(Opened.Session->sDraftId, _sBody, 0).eOutcome
			== application::E_DRAFT_OUTCOME::Ok);
		const application::S_SAVE_RESULT Result = Save.Save(Opened.Session->sDraftId);
		REQUIRE(Result.eOutcome == application::E_SAVE_OUTCOME::Saved);
		REQUIRE(Result.Card.has_value());
		return(*Result.Card);
	}

	std::size_t revision_count(C_FIXTURE& _Fixture, const std::string& _sCardId)
	{
		std::vector<domain::S_CARD_REVISION> Revisions;
		REQUIRE(_Fixture.Repo().ListRevisions(_sCardId, &Revisions) == storage::E_REPO_RESULT::Ok);
		return(Revisions.size());
	}

	std::size_t event_count(C_FIXTURE& _Fixture, const std::string& _sDocumentId)
	{
		std::vector<domain::S_EDIT_EVENT> Events;
		REQUIRE(_Fixture.Repo().ListEvents(_sDocumentId, &Events) == storage::E_REPO_RESULT::Ok);
		return(Events.size());
	}

	domain::S_CARD stored_card(C_FIXTURE& _Fixture, const std::string& _sCardId)
	{
		domain::S_CARD Card;
		REQUIRE(_Fixture.Repo().GetCard(_sCardId, &Card) == storage::E_REPO_RESULT::Ok);
		return(Card);
	}

	std::vector<std::string> revision_bodies(application::C_HISTORY_SERVICE& _History, const std::string& _sCardId)
	{
		std::vector<domain::S_CARD_REVISION> Revisions;
		REQUIRE(_History.ListCardRevisions(_sCardId, &Revisions) == application::E_HISTORY_RESULT::Ok);
		std::vector<std::string> Bodies;
		for (const domain::S_CARD_REVISION& Revision : Revisions) { Bodies.push_back(Revision.sBody); }
		return(Bodies);
	}

	void require_json_string(const text::S_JSON_VALUE& _Object, const char* _pszKey, const std::string& _sExpected)
	{
		const text::S_JSON_VALUE* pValue = _Object.Find(_pszKey);
		REQUIRE(pValue != nullptr);
		REQUIRE(pValue->eKind == text::E_JSON_KIND::String);
		REQUIRE(pValue->sText == _sExpected);
	}
}

// 대응 원본: tests/integration/test_history_service.py::test_history_lists_every_previous_string_and_document_events_newest_first
TEST_CASE("PLAN-W7-0001 history lists every previous string and document events newest first", "[store][storage][PLAN-W7-0001]")
{
	C_FIXTURE Fixture("w70001");
	const domain::S_CARD Initial = create_history_card(Fixture);
	const domain::S_CARD Second = save_body(Fixture, Initial, u8s(u8"둘째 본문"));
	save_body(Fixture, Second, u8s(u8"셋째 본문"));
	application::C_HISTORY_SERVICE History(Fixture.Db(), Fixture.Repo(), fixed_clock(5000), sequential_ids("list"));

	REQUIRE(revision_bodies(History, Initial.sId)
		== std::vector<std::string>{ u8s(u8"셋째 본문"), u8s(u8"둘째 본문"), u8s(u8"첫 본문") });
	std::vector<domain::S_EDIT_EVENT> Events;
	REQUIRE(History.ListDocumentEvents(Initial.sDocumentId, &Events) == application::E_HISTORY_RESULT::Ok);
	std::vector<domain::E_EVENT_TYPE> Types;
	for (const domain::S_EDIT_EVENT& Event : Events) { Types.push_back(Event.eEventType); }
	for (std::size_t i = 1; i < Events.size(); ++i)
	{
		REQUIRE(Events[i - 1].nEventSeq.has_value());
		REQUIRE(Events[i].nEventSeq.has_value());
		REQUIRE(*Events[i - 1].nEventSeq > *Events[i].nEventSeq);
	}
	REQUIRE(Types == std::vector<domain::E_EVENT_TYPE>{
		domain::E_EVENT_TYPE::Update, domain::E_EVENT_TYPE::Update, domain::E_EVENT_TYPE::Create });
}

// 대응 원본: tests/integration/test_history_service.py::test_restore_creates_child_of_current_and_preserves_both_sides
TEST_CASE("PLAN-W7-0002 restore creates child of current and preserves both sides", "[store][storage][PLAN-W7-0002][WTL-CAP-PD-020][WTL-CAP-NC-024]")
{
	C_FIXTURE Fixture("w70002");
	const domain::S_CARD Initial = create_history_card(Fixture);
	const domain::S_CARD Second = save_body(Fixture, Initial, u8s(u8"복구 직전 본문"));
	application::C_HISTORY_SERVICE History(Fixture.Db(), Fixture.Repo(), fixed_clock(5000), sequential_ids("restore"));

	application::S_RESTORE_RESULT Result;
	REQUIRE(History.Restore(Initial.sId, "revision-initial", &Result) == application::E_HISTORY_RESULT::Ok);

	REQUIRE(Result.Card.sBody == u8s(u8"첫 본문"));
	REQUIRE(Result.Card.sBodyHash == storage::TextHash(u8s(u8"첫 본문")));
	REQUIRE(Result.Card.eSource == domain::E_CARD_SOURCE::Restore);
	REQUIRE(Result.Revision.sParentRevisionId == Second.sCurrentRevisionId);
	REQUIRE(Result.Revision.sBody == u8s(u8"첫 본문"));
	REQUIRE(Result.Revision.eSource == domain::E_REVISION_SOURCE::Restore);
	REQUIRE(Result.Event.eEventType == domain::E_EVENT_TYPE::Restore);
	REQUIRE(Result.Event.eSource == domain::E_EVENT_SOURCE::Restore);
	text::S_JSON_VALUE Details;
	REQUIRE(text::JsonParse(Result.Event.sDetailsJson, &Details));
	REQUIRE(Details.eKind == text::E_JSON_KIND::Object);
	REQUIRE(Details.Members.size() == 2);
	require_json_string(Details, "target_revision_id", "revision-initial");
	REQUIRE(Second.sCurrentRevisionId.has_value());
	require_json_string(Details, "previous_revision_id", *Second.sCurrentRevisionId);
	REQUIRE(revision_bodies(History, Initial.sId)
		== std::vector<std::string>{ u8s(u8"첫 본문"), u8s(u8"복구 직전 본문"), u8s(u8"첫 본문") });
	REQUIRE(History.AssertCardRevisionInvariant(Initial.sId) == application::E_HISTORY_RESULT::Ok);
}

// 대응 원본: tests/integration/test_history_service.py::test_restore_rejects_current_revision_without_creating_history
TEST_CASE("PLAN-W7-0003 restore rejects current revision without creating history", "[store][storage][PLAN-W7-0003]")
{
	C_FIXTURE Fixture("w70003");
	const domain::S_CARD Card = create_history_card(Fixture);
	application::C_HISTORY_SERVICE History(Fixture.Db(), Fixture.Repo(), fixed_clock(5000), sequential_ids("reject"));

	application::S_RESTORE_RESULT Result;
	Result.Card.sId = "untouched";
	REQUIRE(History.Restore(Card.sId, "revision-initial", &Result) == application::E_HISTORY_RESULT::Invalid);
	REQUIRE(Fixture.Db().LastError().find("현재 리비전") != std::string::npos);
	REQUIRE(Result.Card.sId == "untouched");

	REQUIRE(revision_count(Fixture, Card.sId) == 1);
	REQUIRE(event_count(Fixture, Card.sDocumentId) == 1);
}

// 대응 원본: tests/integration/test_history_service.py::test_restore_failure_rolls_back_event_revision_and_card
TEST_CASE("PLAN-W7-0004 restore failure rolls back event revision and card", "[store][storage][PLAN-W7-0004]")
{
	C_FIXTURE Fixture("w70004");
	const domain::S_CARD Initial = create_history_card(Fixture);
	const domain::S_CARD Current = save_body(Fixture, Initial, u8s(u8"복구 전 본문"));
	application::C_HISTORY_SERVICE History(Fixture.Db(), Fixture.Repo(), fixed_clock(5000), sequential_ids("failed-restore"));
	REQUIRE(Fixture.Db().Execute(u8s(
		u8"CREATE TRIGGER fail_restore_card_update "
		u8"BEFORE UPDATE ON cards "
		u8"WHEN NEW.body = '첫 본문' "
		u8"BEGIN "
		u8"SELECT RAISE(ABORT, '의도한 복구 실패'); "
		u8"END")));

	application::S_RESTORE_RESULT Result;
	Result.Card.sId = "untouched";
	REQUIRE(History.Restore(Initial.sId, "revision-initial", &Result) == application::E_HISTORY_RESULT::Failed);
	// SQLite 사유는 UTF-8 바이트다.
	REQUIRE(Fixture.Db().LastError().find(u8s(u8"의도한 복구 실패")) != std::string::npos);
	REQUIRE(Result.Card.sId == "untouched");

	REQUIRE(stored_card(Fixture, Initial.sId) == Current);
	REQUIRE(revision_count(Fixture, Initial.sId) == 2);
	REQUIRE(event_count(Fixture, Initial.sDocumentId) == 2);
	REQUIRE(History.AssertCardRevisionInvariant(Initial.sId) == application::E_HISTORY_RESULT::Ok);
}

// 대응 원본: tests/integration/test_history_service.py::test_restore_makes_existing_draft_stale_and_save_stops_with_comparison
TEST_CASE("PLAN-W7-0005 restore makes existing draft stale and save stops with comparison", "[store][storage][PLAN-W7-0005]")
{
	C_FIXTURE Fixture("w70005");
	const domain::S_CARD Initial = create_history_card(Fixture);
	const domain::S_CARD Current = save_body(Fixture, Initial, u8s(u8"복구 전 본문"));
	application::C_REPOSITORY_DRAFT_STORE Store(Fixture.Db(), Fixture.Repo());
	application::C_DRAFT_COORDINATOR Drafts(
		Store, 2000, fixed_clock(6000), fixed_clock(0), fixed_clock(0),
		[]() { return(std::string("draft-before-restore")); });
	const auto Opened = Drafts.OpenCard(Current);
	REQUIRE(Opened.Session.has_value());
	const std::string sDraftId = Opened.Session->sDraftId;
	REQUIRE(Drafts.UpdateSession(sDraftId, u8s(u8"잔존 draft"), 0).eOutcome == application::E_DRAFT_OUTCOME::Ok);
	const auto Protected = Drafts.ProtectNow(sDraftId);
	REQUIRE((Protected.eOutcome == application::E_DRAFT_OUTCOME::Ok
		|| Protected.eOutcome == application::E_DRAFT_OUTCOME::NoOp));
	application::C_HISTORY_SERVICE History(Fixture.Db(), Fixture.Repo(), fixed_clock(7000), sequential_ids("stale-restore"));
	application::S_RESTORE_RESULT Restored;
	REQUIRE(History.Restore(Initial.sId, "revision-initial", &Restored) == application::E_HISTORY_RESULT::Ok);

	application::C_SAVE_COORDINATOR Save(
		Fixture.Db(), Fixture.Repo(), Drafts, fixed_clock(8000), sequential_ids("stale-save"));
	const application::S_SAVE_RESULT Result = Save.Save(sDraftId);

	REQUIRE(Result.eOutcome == application::E_SAVE_OUTCOME::Conflict);
	REQUIRE(Result.Conflict.has_value());
	REQUIRE(Result.Conflict->sCommittedText == Restored.Card.sBody);
	REQUIRE(Result.Conflict->sDraftText == u8s(u8"잔존 draft"));
	REQUIRE(stored_card(Fixture, Initial.sId) == Restored.Card);
	domain::S_DRAFT StoredDraft;
	REQUIRE(Fixture.Repo().GetDraft(sDraftId, &StoredDraft) == storage::E_REPO_RESULT::Ok);
	REQUIRE(StoredDraft.sDraftText == u8s(u8"잔존 draft"));
}

// 대응 원본: tests/integration/test_history_service.py::test_invariant_detects_card_body_hash_mismatch
TEST_CASE("PLAN-W7-0006 invariant detects card body hash mismatch", "[store][storage][PLAN-W7-0006]")
{
	C_FIXTURE Fixture("w70006");
	const domain::S_CARD Card = create_history_card(Fixture);
	application::C_HISTORY_SERVICE History(Fixture.Db(), Fixture.Repo(), fixed_clock(5000), sequential_ids("invariant"));

	REQUIRE_FALSE(Fixture.Db().Execute(u8s(u8"UPDATE cards SET body = '손상된 본문' WHERE id = 'card-history'")));
	// 트리거 문구는 UTF-8 바이트다.
	REQUIRE(Fixture.Db().LastError().find(u8s(u8"현재 리비전")) != std::string::npos);
	REQUIRE(History.AssertCardRevisionInvariant(Card.sId) == application::E_HISTORY_RESULT::Ok);
}

// 대응 원본: tests/integration/test_history_service.py::test_revision_diff_requires_same_card
TEST_CASE("PLAN-W7-0007 revision diff requires same card", "[store][storage][PLAN-W7-0007]")
{
	C_FIXTURE Fixture("w70007");
	const domain::S_CARD First = create_history_card(Fixture);
	domain::S_NEW_CAPTURE_OPERATION Operation;
	Operation.sId          = "operation-second";
	Operation.sDocumentId  = First.sDocumentId;
	Operation.eSource      = domain::E_CAPTURE_OPERATION_SOURCE::Typing;
	Operation.eSplitPolicy = domain::E_SPLIT_POLICY::Keep;
	Operation.nCreatedAtUs = 3000;
	domain::S_NEW_CARD NewCard;
	NewCard.sId             = "card-second";
	NewCard.sRevisionId     = "revision-second";
	NewCard.sEventId        = "event-second";
	NewCard.nPositionKey    = 2048;
	NewCard.sBody           = u8s(u8"다른 카드");
	NewCard.eCardSource     = domain::E_CARD_SOURCE::Typing;
	NewCard.eEventSource    = domain::E_EVENT_SOURCE::Typing;
	NewCard.eRevisionSource = domain::E_REVISION_SOURCE::Edit;
	NewCard.nCreatedAtUs    = 3000;
	std::vector<domain::S_CARD> Cards;
	REQUIRE(Fixture.Repo().CreateCards(Operation, { NewCard }, &Cards) == storage::E_REPO_RESULT::Ok);
	const domain::S_CARD Second = Cards.front();
	application::C_HISTORY_SERVICE History(Fixture.Db(), Fixture.Repo(), fixed_clock(5000), sequential_ids("diff"));

	domain::S_TEXT_DIFF Diff;
	REQUIRE(History.DiffRevisions(
		First.sCurrentRevisionId.value_or(""), Second.sCurrentRevisionId.value_or(""), &Diff)
		== application::E_HISTORY_RESULT::Invalid);
	REQUIRE(Fixture.Db().LastError().find("서로 다른 카드") != std::string::npos);
}
