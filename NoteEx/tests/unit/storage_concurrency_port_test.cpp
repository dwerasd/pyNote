#include "backup_test_support.h"

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/history_service.h"
#include "pynote/core/domain/events.h"
#include "pynote/core/domain/paragraph_parser.h"

#include <process.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 파이썬 원본 tests/integration/test_storage_concurrency.py 의 시험 이식이다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain      = pynote::core::domain;
	namespace storage     = pynote::core::storage;

	using backup_support::C_TEMP_TREE;
	using backup_support::u8s;

	// 최신 스키마 데이터베이스와 저장소 한 벌이다. conftest 의 database/repositories 픽스처 자리다.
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

		const std::string&       Path() const { return(m_sPath); }
		storage::C_DATABASE&     Db() { return(m_Database); }
		storage::C_REPOSITORIES& Repo() { return(m_Repositories); }

	private:
		C_TEMP_TREE             m_Tree;
		std::string             m_sPath;
		storage::C_DATABASE     m_Database;
		storage::C_REPOSITORIES m_Repositories;
	};

	application::IdFactory sequential_ids(const std::string& _sPrefix)
	{
		auto pNumber = std::make_shared<int>(0);
		return([pNumber, _sPrefix]() { return(_sPrefix + "-" + std::to_string(++(*pNumber))); });
	}

	// 원본 _create_cards.
	std::vector<domain::S_CARD> create_cards(C_FIXTURE& _Fixture, const std::vector<std::string>& _Bodies)
	{
		domain::S_DOCUMENT Document;
		Document.sId          = "document-race";
		Document.sTitle       = u8s(u8"동시성 테스트");
		Document.nCreatedAtUs = 1000;
		Document.nUpdatedAtUs = 1000;
		REQUIRE(_Fixture.Repo().CreateDocument(Document) == storage::E_REPO_RESULT::Ok);

		domain::C_PARAGRAPH_PARSER Parser;
		application::C_CARD_SERVICE Service(
			_Fixture.Db(), _Fixture.Repo(), Parser,
			[]() { return(std::int64_t{ 2000 }); },
			sequential_ids("create"));
		std::vector<domain::S_CARD> Cards;
		for (const std::string& sBody : _Bodies)
		{
			domain::S_CARD Card;
			REQUIRE(Service.CreateCard(
				"document-race", sBody, domain::E_CAPTURE_OPERATION_SOURCE::Typing, std::nullopt, &Card)
				== application::E_CARD_SERVICE_RESULT::Ok);
			Cards.push_back(Card);
		}
		return(Cards);
	}

	// 원본 _commit_body. 주어진 연결에서 본문을 바꾸는 저장 하나를 커밋한다.
	domain::S_CARD commit_body(
		storage::C_DATABASE&     _Database,
		storage::C_REPOSITORIES& _Repositories,
		const std::string&       _sCardId,
		const std::string&       _sBody,
		const std::string&       _sSuffix)
	{
		storage::C_TRANSACTION Transaction(_Database);
		REQUIRE(Transaction.IsActive());

		domain::S_CARD Card;
		REQUIRE(_Repositories.GetCard(_sCardId, &Card) == storage::E_REPO_RESULT::Ok);
		REQUIRE(Card.sCurrentRevisionId.has_value());

		domain::S_EDIT_EVENT Event;
		Event.sEventId      = "event-" + _sSuffix;
		Event.sDocumentId   = Card.sDocumentId;
		Event.sCardId       = Card.sId;
		Event.eEventType    = domain::E_EVENT_TYPE::Update;
		Event.eSource       = domain::E_EVENT_SOURCE::Edit;
		Event.nOccurredAtUs = 10000;
		Event.sDetailsJson  = "{}";
		domain::S_EDIT_EVENT Stored;
		REQUIRE(_Repositories.CreateEvent(Event, &Stored) == storage::E_REPO_RESULT::Ok);
		REQUIRE(Stored.nEventSeq.has_value());

		const std::string sRevisionId = "revision-" + _sSuffix;
		domain::S_CARD_REVISION Revision;
		Revision.sId               = sRevisionId;
		Revision.sCardId           = Card.sId;
		Revision.nEventSeq         = *Stored.nEventSeq;
		Revision.sParentRevisionId = Card.sCurrentRevisionId;
		Revision.sBody             = _sBody;
		Revision.sBodyHash         = storage::TextHash(_sBody);
		Revision.eSource           = domain::E_REVISION_SOURCE::Edit;
		Revision.nCreatedAtUs      = 10000;
		REQUIRE(_Repositories.CreateRevision(Revision) == storage::E_REPO_RESULT::Ok);

		domain::S_CARD Updated = Card;
		Updated.sBody              = _sBody;
		Updated.sBodyHash          = storage::TextHash(_sBody);
		Updated.sCurrentRevisionId = sRevisionId;
		Updated.nUpdatedAtUs       = 10000;
		REQUIRE(_Repositories.AdvanceCardRevision(Updated, *Card.sCurrentRevisionId)
			== storage::E_REPO_RESULT::Ok);
		REQUIRE(Transaction.Commit());
		return(Updated);
	}

	bool has_event(C_FIXTURE& _Fixture, const std::string& _sDocumentId, domain::E_EVENT_TYPE _eType)
	{
		std::vector<domain::S_EDIT_EVENT> Events;
		REQUIRE(_Fixture.Repo().ListEvents(_sDocumentId, &Events) == storage::E_REPO_RESULT::Ok);
		for (const domain::S_EDIT_EVENT& Event : Events)
		{
			if (Event.eEventType == _eType) { return(true); }
		}
		return(false);
	}
}

// 대응 원본: tests/integration/test_storage_concurrency.py::test_history_restore_rejects_base_changed_by_separate_connection
TEST_CASE("PLAN-W1-0021 history restore rejects base changed by separate connection", "[store][storage][PLAN-W1-0021][WTL-CAP-NC-023]")
{
	C_FIXTURE Fixture("p0021");
	const std::vector<domain::S_CARD> Cards = create_cards(Fixture, { u8s(u8"복구 대상") });
	const domain::S_CARD Initial = Cards[0];
	const domain::S_CARD Current = commit_body(
		Fixture.Db(), Fixture.Repo(), Initial.sId, u8s(u8"현재 본문"), "before-restore");

	storage::C_DATABASE Other;
	REQUIRE(Other.Open(Fixture.Path()));
	storage::C_REPOSITORIES OtherRepositories(Other);

	// 원본처럼 경쟁 커밋을 주입된 시계 안에서 낸다.
	application::C_HISTORY_SERVICE History(
		Fixture.Db(), Fixture.Repo(),
		[&]()
		{
			commit_body(Other, OtherRepositories, Current.sId, u8s(u8"경쟁 저장"), "restore-race");
			return(std::int64_t{ 20000 });
		},
		sequential_ids("restore"));

	application::S_RESTORE_RESULT Result;
	REQUIRE(History.Restore(Initial.sId, Initial.sCurrentRevisionId.value_or(""), &Result)
		== application::E_HISTORY_RESULT::Conflict);
	REQUIRE(Fixture.Db().LastError().rfind("복구 기준", 0) == 0);

	domain::S_CARD Stored;
	REQUIRE(Fixture.Repo().GetCard(Initial.sId, &Stored) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Stored.sBody == u8s(u8"경쟁 저장"));
	REQUIRE_FALSE(has_event(Fixture, Initial.sDocumentId, domain::E_EVENT_TYPE::Restore));
}

// 대응 원본: tests/integration/test_storage_concurrency.py::test_move_rejects_base_changed_by_separate_connection
TEST_CASE("PLAN-W1-0022 move rejects base changed by separate connection", "[store][storage][PLAN-W1-0022]")
{
	C_FIXTURE Fixture("p0022");
	const std::vector<domain::S_CARD> Cards = create_cards(Fixture, { "A", "B" });
	const domain::S_CARD& First  = Cards[0];
	const domain::S_CARD& Second = Cards[1];

	storage::C_DATABASE Other;
	REQUIRE(Other.Open(Fixture.Path()));
	storage::C_REPOSITORIES OtherRepositories(Other);

	// 원본처럼 경쟁 커밋을 주입된 시계 안에서 낸다 - 기준을 읽은 뒤, 트랜잭션을 열기 전이다.
	int nClockCalls = 0;
	domain::C_PARAGRAPH_PARSER Parser;
	application::C_CARD_SERVICE Service(
		Fixture.Db(), Fixture.Repo(), Parser,
		[&]()
		{
			++nClockCalls;
			commit_body(Other, OtherRepositories, Second.sId, u8s(u8"B 경쟁 저장"), "move-race");
			return(std::int64_t{ 20000 });
		},
		sequential_ids("move"));

	domain::S_CARD Moved;
	REQUIRE(Service.MoveCard(Second.sId, First.sId, &Moved) == application::E_CARD_SERVICE_RESULT::Conflict);
	REQUIRE(Fixture.Db().LastError().find("이동 기준") != std::string::npos);
	REQUIRE(nClockCalls == 1);

	std::vector<domain::S_CARD> Active;
	REQUIRE(Service.ListActiveCards(First.sDocumentId, application::E_CARD_SORT_MODE::Position, &Active)
		== application::E_CARD_SERVICE_RESULT::Ok);
	std::vector<std::string> Ids;
	for (const domain::S_CARD& Card : Active) { Ids.push_back(Card.sId); }
	REQUIRE(Ids == std::vector<std::string>{ First.sId, Second.sId });
	REQUIRE_FALSE(has_event(Fixture, First.sDocumentId, domain::E_EVENT_TYPE::Move));
}

// 대응 원본: tests/integration/test_storage_concurrency.py::test_empty_cleanup_delete_rejects_concurrent_nonempty_commit
TEST_CASE("PLAN-W1-0023 empty cleanup delete rejects concurrent nonempty commit", "[store][storage][PLAN-W1-0023]")
{
	C_FIXTURE Fixture("p0023");
	const std::vector<domain::S_CARD> Cards = create_cards(Fixture, { u8s(u8"비울 본문") });
	const domain::S_CARD Empty = commit_body(
		Fixture.Db(), Fixture.Repo(), Cards[0].sId, "", "empty-before-cleanup");
	REQUIRE(Empty.sCurrentRevisionId.has_value());

	storage::C_DATABASE Other;
	REQUIRE(Other.Open(Fixture.Path()));
	storage::C_REPOSITORIES OtherRepositories(Other);
	const domain::S_CARD Competing = commit_body(
		Other, OtherRepositories, Empty.sId, u8s(u8"정리 직전 경쟁 저장"), "cleanup-race");

	domain::C_PARAGRAPH_PARSER Parser;
	application::C_CARD_SERVICE Service(
		Fixture.Db(), Fixture.Repo(), Parser,
		[]() { return(std::int64_t{ 30000 }); },
		sequential_ids("cleanup"));
	domain::S_CARD Deleted;
	REQUIRE(Service.SoftDelete(Empty.sId, Empty.sCurrentRevisionId, true, std::nullopt, &Deleted)
		== application::E_CARD_SERVICE_RESULT::Conflict);
	// 원본처럼 문구로 거절 사유가 빈 본문 조건이 아니라 리비전임을 확인한다.
	REQUIRE(Fixture.Db().LastError().find("삭제 기준 리비전") != std::string::npos);
	// 빈 본문 조건을 끈 채로도 같은 낡은 기준이 거절된다.
	REQUIRE(Service.SoftDelete(Empty.sId, Empty.sCurrentRevisionId, false, std::nullopt, &Deleted)
		== application::E_CARD_SERVICE_RESULT::Conflict);

	domain::S_CARD Stored;
	REQUIRE(Fixture.Repo().GetCard(Empty.sId, &Stored) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Stored.sBody == Competing.sBody);
	REQUIRE(Stored.sCurrentRevisionId == Competing.sCurrentRevisionId);
	REQUIRE_FALSE(Stored.nDeletedAtUs.has_value());
	REQUIRE_FALSE(has_event(Fixture, Cards[0].sDocumentId, domain::E_EVENT_TYPE::Delete));
}
