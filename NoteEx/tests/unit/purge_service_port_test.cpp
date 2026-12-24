#include "backup_test_support.h"
#include "legacy_split_graph_support.h"

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/purge_service.h"
#include "pynote/core/domain/events.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/text/json_value.h"

#include <process.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 파이썬 원본 tests/integration/test_purge_service.py, test_legacy_split_graph.py,
// test_file_binding_repository.py 의 purge 시험 이식이다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain      = pynote::core::domain;
	namespace storage     = pynote::core::storage;
	namespace text        = pynote::core::text;

	using backup_support::C_TEMP_TREE;
	using backup_support::u8s;

	constexpr std::int64_t DAY_US = std::int64_t{ 24 } * 60 * 60 * 1000000;
	constexpr std::int64_t NOW_US = 100 * DAY_US;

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
		return([pNumber, _sPrefix]() { return(_sPrefix + "-" + std::to_string((*pNumber)++)); });
	}

	application::Clock fixed_clock(std::int64_t _nValue)
	{
		return([_nValue]() { return(_nValue); });
	}

	// 원본 _document.
	domain::S_DOCUMENT create_document(C_FIXTURE& _Fixture, const std::string& _sId, const std::string& _sTitle)
	{
		domain::S_DOCUMENT Document;
		Document.sId          = _sId;
		Document.sTitle       = _sTitle;
		Document.nCreatedAtUs = 1;
		Document.nUpdatedAtUs = 1;
		REQUIRE(_Fixture.Repo().CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
		return(Document);
	}

	domain::S_CARD create_card(application::C_CARD_SERVICE& _Service, const std::string& _sDocumentId, const std::string& _sBody)
	{
		domain::S_CARD Card;
		REQUIRE(_Service.CreateCard(
			_sDocumentId, _sBody, domain::E_CAPTURE_OPERATION_SOURCE::Typing, std::nullopt, &Card)
			== application::E_CARD_SERVICE_RESULT::Ok);
		return(Card);
	}

	void soft_delete(application::C_CARD_SERVICE& _Service, const std::string& _sCardId, domain::S_CARD* _pOut)
	{
		REQUIRE(_Service.SoftDelete(_sCardId, std::nullopt, false, std::nullopt, _pOut)
			== application::E_CARD_SERVICE_RESULT::Ok);
	}

	std::int64_t scalar_int(C_FIXTURE& _Fixture, const std::string& _sSql)
	{
		sqlite3_stmt* pStmt = nullptr;
		REQUIRE(::sqlite3_prepare_v2(_Fixture.Db().Handle(), _sSql.c_str(), -1, &pStmt, nullptr) == SQLITE_OK);
		REQUIRE(::sqlite3_step(pStmt) == SQLITE_ROW);
		const std::int64_t nValue = ::sqlite3_column_int64(pStmt, 0);
		::sqlite3_finalize(pStmt);
		return(nValue);
	}

	// 첫 열을 문자열로, NULL 은 nullopt 로 모은다.
	std::vector<std::optional<std::string>> column_values(C_FIXTURE& _Fixture, const std::string& _sSql)
	{
		sqlite3_stmt* pStmt = nullptr;
		REQUIRE(::sqlite3_prepare_v2(_Fixture.Db().Handle(), _sSql.c_str(), -1, &pStmt, nullptr) == SQLITE_OK);
		std::vector<std::optional<std::string>> Values;
		int nStep = 0;
		while ((nStep = ::sqlite3_step(pStmt)) == SQLITE_ROW)
		{
			if (::sqlite3_column_type(pStmt, 0) == SQLITE_NULL) { Values.push_back(std::nullopt); continue; }
			Values.push_back(std::string(reinterpret_cast<const char*>(::sqlite3_column_text(pStmt, 0))));
		}
		REQUIRE(nStep == SQLITE_DONE);
		::sqlite3_finalize(pStmt);
		return(Values);
	}

	// 원본 PRAGMA foreign_key_check 가 빈 목록임을 본다.
	bool foreign_keys_clean(C_FIXTURE& _Fixture)
	{
		return(column_values(_Fixture, "PRAGMA foreign_key_check").empty());
	}

	std::int64_t binding_count(C_FIXTURE& _Fixture)
	{
		return(scalar_int(_Fixture, "SELECT COUNT(*) FROM card_file_bindings"));
	}

	domain::S_FILE_BINDING binding(const domain::S_CARD& _Card, const std::string& _sPath, const std::string& _sPathKey)
	{
		domain::S_FILE_BINDING Binding;
		Binding.sCardId          = _Card.sId;
		Binding.sPath            = _sPath;
		Binding.sPathKey         = _sPathKey;
		Binding.sEncoding        = "utf-8";
		Binding.bBom             = false;
		Binding.eNewline         = domain::E_NEWLINE_KIND::Lf;
		Binding.bTrailingNewline = true;
		Binding.nBoundAtUs       = 1000;
		return(Binding);
	}

	void require_redacted_details(const std::string& _sDetails)
	{
		text::S_JSON_VALUE Details;
		REQUIRE(text::JsonParse(_sDetails, &Details));
		const text::S_JSON_VALUE* pFlag = Details.Find("purge_redacted");
		REQUIRE(pFlag != nullptr);
		REQUIRE(pFlag->eKind == text::E_JSON_KIND::Bool);
		REQUIRE(pFlag->bValue);
		REQUIRE(_sDetails.find(u8s(application::PURGE_REDACTED_MARKER)) != std::string::npos);
	}
}

// 대응 원본: tests/integration/test_legacy_split_graph.py::test_purge_handles_legacy_merge_lineage_and_redacts_shared_event
TEST_CASE("PLAN-W1-0009 purge handles legacy merge lineage and redacts shared event", "[store][storage][PLAN-W1-0009]")
{
	C_FIXTURE Fixture("p0009");
	create_document(Fixture, "legacy-purge", u8s(u8"legacy graph 검증"));
	const auto Graph = legacy_graph_support::seed_legacy_graph(
		Fixture.Db(), Fixture.Repo(), "legacy-purge", "purge-merge", domain::E_LINEAGE_RELATION_TYPE::Merge);
	const domain::S_CARD Purged = Graph.Parents[0];

	application::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), fixed_clock(NOW_US));
	application::S_PURGE_RESULT Result;
	REQUIRE(Purge.PurgeCard(Purged.sId, 30, &Result) == application::E_PURGE_RESULT::Ok);

	REQUIRE(Result.nRedactedEventCount == 1);
	domain::S_EDIT_EVENT Event;
	REQUIRE(Fixture.Repo().GetEvent(*Graph.TransformationEvent.nEventSeq, &Event) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Event.sDetailsJson.find(Purged.sId) == std::string::npos);
	REQUIRE(Purged.sCurrentRevisionId.has_value());
	REQUIRE(Event.sDetailsJson.find(*Purged.sCurrentRevisionId) == std::string::npos);
	require_redacted_details(Event.sDetailsJson);
	domain::S_CARD Card;
	REQUIRE(Fixture.Repo().GetCard(Graph.Parents[1].sId, &Card) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Fixture.Repo().GetCard(Graph.Children[0].sId, &Card) == storage::E_REPO_RESULT::Ok);
	std::vector<domain::S_CARD_LINEAGE> Lineage;
	REQUIRE(Fixture.Repo().ListLineageForCard(Graph.Children[0].sId, &Lineage) == storage::E_REPO_RESULT::Ok);
	std::vector<std::string> ParentIds;
	for (const domain::S_CARD_LINEAGE& Row : Lineage) { ParentIds.push_back(Row.sParentCardId); }
	REQUIRE(ParentIds == std::vector<std::string>{ Graph.Parents[1].sId });
	REQUIRE(foreign_keys_clean(Fixture));
}

// 대응 원본: tests/integration/test_purge_service.py::test_card_purge_redacts_shared_operation_and_never_reuses_sequences
TEST_CASE("PLAN-W1-0010 card purge redacts shared operation and never reuses sequences", "[store][storage][PLAN-W1-0010][WTL-CAP-PD-039]")
{
	C_FIXTURE Fixture("p0010");
	const domain::S_DOCUMENT Document = create_document(Fixture, "document", u8s(u8"purge 검증"));
	domain::C_PARAGRAPH_PARSER Parser;
	application::C_CARD_SERVICE Service(
		Fixture.Db(), Fixture.Repo(), Parser, fixed_clock(10), sequential_ids("id"));

	std::vector<domain::S_CARD> Cards;
	REQUIRE(Service.CreateCards(
		Document.sId, u8s(u8"개인정보 원문\n\n남길 문단"), domain::E_CAPTURE_OPERATION_SOURCE::Paste,
		true, std::nullopt, &Cards) == application::E_CARD_SERVICE_RESULT::Ok);
	REQUIRE(Cards.size() == 2);
	const domain::S_CARD First   = Cards[0];
	const domain::S_CARD Sibling = Cards[1];
	domain::S_CARD Deleted;
	soft_delete(Service, First.sId, &Deleted);
	REQUIRE(Deleted.nDeletedAtUs == std::optional<std::int64_t>{ 10 });
	const std::int64_t nMaxEventBefore = scalar_int(Fixture, "SELECT MAX(event_seq) FROM edit_events");

	application::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), fixed_clock(NOW_US));
	application::S_PURGE_RESULT Result;
	REQUIRE(Purge.PurgeCard(First.sId, 30, &Result) == application::E_PURGE_RESULT::Ok);

	REQUIRE(Result.nRedactedOperationCount == 1);
	domain::S_CARD Card;
	REQUIRE(Fixture.Repo().GetCard(First.sId, &Card) == storage::E_REPO_RESULT::NotFound);
	REQUIRE(Fixture.Repo().GetCard(Sibling.sId, &Card) == storage::E_REPO_RESULT::Ok);
	domain::S_CAPTURE_OPERATION Operation;
	REQUIRE(Fixture.Repo().GetCaptureOperation(Sibling.sOperationId, &Operation) == storage::E_REPO_RESULT::Ok);
	REQUIRE_FALSE(Operation.sOriginalText.has_value());
	REQUIRE_FALSE(Operation.sOriginalHash.has_value());
	REQUIRE(Operation.nOriginalRedactedAtUs == std::optional<std::int64_t>{ NOW_US });
	bool bAvailable = true;
	REQUIRE(Fixture.Repo().OperationReconstructionAvailable(Sibling.sId, &bAvailable) == storage::E_REPO_RESULT::Ok);
	REQUIRE_FALSE(bAvailable);
	REQUIRE(foreign_keys_clean(Fixture));

	const domain::S_CARD CreatedAfter = create_card(Service, Document.sId, u8s(u8"purge 이후"));
	std::vector<domain::S_EDIT_EVENT> Events;
	REQUIRE(Fixture.Repo().ListEvents(Document.sId, &Events) == storage::E_REPO_RESULT::Ok);
	std::int64_t nNewEvent = 0;
	for (const domain::S_EDIT_EVENT& Event : Events) { nNewEvent = (std::max)(nNewEvent, Event.nEventSeq.value_or(0)); }
	REQUIRE(CreatedAfter.nCaptureSeq > Sibling.nCaptureSeq);
	REQUIRE(nNewEvent > nMaxEventBefore);
}

// 대응 원본: tests/integration/test_purge_service.py::test_purge_split_parent_preserves_and_redacts_shared_event
TEST_CASE("PLAN-W1-0011 purge split parent preserves and redacts shared event", "[store][storage][PLAN-W1-0011]")
{
	C_FIXTURE Fixture("p0011");
	const domain::S_DOCUMENT Document = create_document(Fixture, "document", u8s(u8"purge 검증"));
	const auto Graph = legacy_graph_support::seed_legacy_graph(
		Fixture.Db(), Fixture.Repo(), Document.sId, "purge-split", domain::E_LINEAGE_RELATION_TYPE::Split);
	const domain::S_CARD Parent = Graph.Parents[0];

	application::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), fixed_clock(NOW_US));
	application::S_PURGE_RESULT Result;
	REQUIRE(Purge.PurgeCard(Parent.sId, 30, &Result) == application::E_PURGE_RESULT::Ok);

	REQUIRE(Result.nRedactedEventCount == 1);
	domain::S_EDIT_EVENT Event;
	REQUIRE(Fixture.Repo().GetEvent(*Graph.TransformationEvent.nEventSeq, &Event) == storage::E_REPO_RESULT::Ok);
	REQUIRE_FALSE(Event.sCardId.has_value());
	REQUIRE(Event.sDetailsJson.find(Parent.sId) == std::string::npos);
	REQUIRE(Parent.sCurrentRevisionId.has_value());
	REQUIRE(Event.sDetailsJson.find(*Parent.sCurrentRevisionId) == std::string::npos);
	require_redacted_details(Event.sDetailsJson);
	for (const domain::S_CARD& Child : Graph.Children)
	{
		domain::S_CARD Card;
		REQUIRE(Fixture.Repo().GetCard(Child.sId, &Card) == storage::E_REPO_RESULT::Ok);
	}
	REQUIRE(foreign_keys_clean(Fixture));
}

// 대응 원본: tests/integration/test_purge_service.py::test_document_purge_cleans_workspace_ui_and_entire_graph
TEST_CASE("PLAN-W1-0012 document purge cleans workspace ui and entire graph", "[store][storage][PLAN-W1-0012]")
{
	C_FIXTURE Fixture("p0012");
	const domain::S_DOCUMENT Document = create_document(Fixture, "document", u8s(u8"purge 검증"));
	domain::C_PARAGRAPH_PARSER Parser;
	application::C_CARD_SERVICE Service(
		Fixture.Db(), Fixture.Repo(), Parser, fixed_clock(10), sequential_ids("doc"));
	const domain::S_CARD Card = create_card(Service, Document.sId, u8s(u8"문서 전체 삭제"));
	domain::S_DOCUMENT Trashed = Document;
	Trashed.nTrashedAtUs = 10;
	REQUIRE(Fixture.Repo().UpdateDocument(Trashed) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Fixture.Db().Execute(
		"INSERT INTO workspace_windows(window_id, open_document_ids_json, active_document_id, updated_at_us) "
		"VALUES ('window-1', '[\"document\"]', 'document', 1)"));
	REQUIRE(Fixture.Db().Execute(
		"INSERT INTO workspace_windows(window_id, open_document_ids_json, active_document_id, updated_at_us) "
		"VALUES ('window-2', '[\"document\"]', 'document', 2)"));
	REQUIRE(Card.sCurrentRevisionId.has_value());
	REQUIRE(Fixture.Db().Execute(
		"INSERT INTO document_ui_states(document_id, selected_card_id, list_scroll_position, sort_mode, "
		"editor_card_id, editor_base_revision_id, editor_cursor_qchar, updated_at_us) "
		"VALUES ('document', '" + Card.sId + "', 3, 'position', '" + Card.sId + "', '"
		+ *Card.sCurrentRevisionId + "', 4, 1)"));

	application::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), fixed_clock(NOW_US));
	application::S_PURGE_RESULT Result;
	REQUIRE(Purge.PurgeDocument(Document.sId, 30, &Result) == application::E_PURGE_RESULT::Ok);

	REQUIRE(Result.nPurgedCardCount == 1);
	domain::S_DOCUMENT StoredDocument;
	REQUIRE(Fixture.Repo().GetDocument(Document.sId, &StoredDocument) == storage::E_REPO_RESULT::NotFound);
	domain::S_CARD StoredCard;
	REQUIRE(Fixture.Repo().GetCard(Card.sId, &StoredCard) == storage::E_REPO_RESULT::NotFound);
	const auto OpenLists = column_values(
		Fixture, "SELECT open_document_ids_json FROM workspace_windows ORDER BY window_id");
	REQUIRE(OpenLists.size() == 2);
	for (const std::optional<std::string>& sList : OpenLists)
	{
		REQUIRE(sList.has_value());
		text::S_JSON_VALUE Decoded;
		REQUIRE(text::JsonParse(*sList, &Decoded));
		REQUIRE(Decoded.eKind == text::E_JSON_KIND::Array);
		REQUIRE(Decoded.Items.empty());
	}
	const auto Actives = column_values(
		Fixture, "SELECT active_document_id FROM workspace_windows ORDER BY window_id");
	REQUIRE(Actives == std::vector<std::optional<std::string>>{ std::nullopt, std::nullopt });
	for (const char* pszTable : {
		"capture_operations", "cards", "card_revisions", "drafts",
		"edit_events", "card_lineage", "document_ui_states" })
	{
		INFO(pszTable);
		REQUIRE(scalar_int(Fixture, std::string("SELECT COUNT(*) FROM ") + pszTable) == 0);
	}
	REQUIRE(foreign_keys_clean(Fixture));
}

// 대응 원본: tests/integration/test_purge_service.py::test_purge_rejects_active_or_unexpired_targets
TEST_CASE("PLAN-W1-0013 purge rejects active or unexpired targets", "[store][storage][PLAN-W1-0013]")
{
	C_FIXTURE Fixture("p0013");
	const domain::S_DOCUMENT Document = create_document(Fixture, "document", u8s(u8"purge 검증"));
	domain::C_PARAGRAPH_PARSER Parser;
	application::C_CARD_SERVICE Service(
		Fixture.Db(), Fixture.Repo(), Parser, fixed_clock(NOW_US), sequential_ids("keep"));
	const domain::S_CARD Card = create_card(Service, Document.sId, u8s(u8"보존"));
	application::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), fixed_clock(NOW_US));
	application::S_PURGE_RESULT Result;

	REQUIRE(Purge.PurgeCard(Card.sId, 30, &Result) == application::E_PURGE_RESULT::Invalid);
	REQUIRE(Fixture.Db().LastError().find("휴지통") != std::string::npos);

	domain::S_CARD Deleted;
	soft_delete(Service, Card.sId, &Deleted);
	REQUIRE(Purge.PurgeCard(Card.sId, 30, &Result) == application::E_PURGE_RESULT::Invalid);
	REQUIRE(Fixture.Db().LastError().find("보존 기간") != std::string::npos);
}

// 대응 원본: tests/integration/test_file_binding_repository.py::test_card_purge_removes_the_binding_row
TEST_CASE("PLAN-W1-9002 card purge removes the binding row", "[store][storage][PLAN-W1-9002][WTL-CAP-FB-019]")
{
	C_FIXTURE Fixture("p9002");
	const domain::S_DOCUMENT Document = create_document(Fixture, "document", u8s(u8"결속 검증"));
	domain::C_PARAGRAPH_PARSER Parser;
	application::C_CARD_SERVICE Service(
		Fixture.Db(), Fixture.Repo(), Parser, fixed_clock(10), sequential_ids("bind"));
	const domain::S_CARD Card = create_card(Service, Document.sId, u8s(u8"purge 대상"));
	REQUIRE(Fixture.Repo().UpsertFileBinding(binding(Card, "C:\\Notes\\A.txt", "c:\\notes\\a.txt"))
		== storage::E_REPO_RESULT::Ok);
	domain::S_CARD Deleted;
	soft_delete(Service, Card.sId, &Deleted);

	application::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), fixed_clock(NOW_US));
	application::S_PURGE_RESULT Result;
	REQUIRE(Purge.PurgeCard(Card.sId, 30, &Result) == application::E_PURGE_RESULT::Ok);

	REQUIRE(binding_count(Fixture) == 0);
	REQUIRE(foreign_keys_clean(Fixture));
}

// 대응 원본: tests/integration/test_file_binding_repository.py::test_document_purge_removes_every_binding_row_of_that_document
TEST_CASE("PLAN-W1-9003 document purge removes every binding row of that document", "[store][storage][PLAN-W1-9003][WTL-CAP-FB-019]")
{
	C_FIXTURE Fixture("p9003");
	const domain::S_DOCUMENT Document = create_document(Fixture, "document", u8s(u8"결속 검증"));
	const domain::S_DOCUMENT Other = create_document(Fixture, "other-document", u8s(u8"결속 검증"));
	domain::C_PARAGRAPH_PARSER Parser;
	application::C_CARD_SERVICE Service(
		Fixture.Db(), Fixture.Repo(), Parser, fixed_clock(10), sequential_ids("bind"));
	const domain::S_CARD First  = create_card(Service, Document.sId, u8s(u8"첫 카드"));
	const domain::S_CARD Second = create_card(Service, Document.sId, u8s(u8"둘째 카드"));
	const domain::S_CARD Kept   = create_card(Service, Other.sId, u8s(u8"남는 카드"));
	REQUIRE(Fixture.Repo().UpsertFileBinding(binding(First, "C:\\Notes\\A.txt", "c:\\notes\\a.txt"))
		== storage::E_REPO_RESULT::Ok);
	REQUIRE(Fixture.Repo().UpsertFileBinding(binding(Second, "C:\\Notes\\B.txt", "c:\\notes\\b.txt"))
		== storage::E_REPO_RESULT::Ok);
	REQUIRE(Fixture.Repo().UpsertFileBinding(binding(Kept, "C:\\Notes\\C.txt", "c:\\notes\\c.txt"))
		== storage::E_REPO_RESULT::Ok);
	domain::S_DOCUMENT Trashed = Document;
	Trashed.nTrashedAtUs = 10;
	REQUIRE(Fixture.Repo().UpdateDocument(Trashed) == storage::E_REPO_RESULT::Ok);

	application::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), fixed_clock(NOW_US));
	application::S_PURGE_RESULT Result;
	REQUIRE(Purge.PurgeDocument(Document.sId, 30, &Result) == application::E_PURGE_RESULT::Ok);

	REQUIRE(binding_count(Fixture) == 1);
	domain::S_FILE_BINDING Stored;
	REQUIRE(Fixture.Repo().GetFileBinding(Kept.sId, &Stored) == storage::E_REPO_RESULT::Ok);
	REQUIRE(foreign_keys_clean(Fixture));
}
