#include "backup_test_support.h"
#include "legacy_split_graph_support.h"

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/purge_service.h"
#include "pynote/core/domain/events.h"
#include "pynote/core/domain/paragraph_parser.h"

#include <process.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 영구 삭제의 실패 원자성·보존 기간 경계·capability 계약이다. 판정 기준은 파이썬 원본
// src/pynote/application/purge_service.py 이며, 실패 주입 케이스는 파이썬 시험에 없다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain      = pynote::core::domain;
	namespace storage     = pynote::core::storage;

	using backup_support::C_TEMP_TREE;
	using backup_support::u8s;

	constexpr std::int64_t DAY_US = std::int64_t{ 24 } * 60 * 60 * 1000000;
	constexpr std::int64_t NOW_US = 100 * DAY_US;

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
		return([pNumber, _sPrefix]() { return(_sPrefix + "-" + std::to_string(++(*pNumber))); });
	}

	application::Clock fixed_clock(std::int64_t _nValue)
	{
		return([_nValue]() { return(_nValue); });
	}

	void execute(C_FIXTURE& _Fixture, const std::string& _sSql)
	{
		INFO(_sSql);
		REQUIRE(_Fixture.Db().Execute(_sSql));
	}

	void create_document(C_FIXTURE& _Fixture, const std::string& _sId)
	{
		domain::S_DOCUMENT Document;
		Document.sId          = _sId;
		Document.sTitle       = _sId;
		Document.nCreatedAtUs = 1;
		Document.nUpdatedAtUs = 1;
		REQUIRE(_Fixture.Repo().CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
	}

	void trash_document(C_FIXTURE& _Fixture, const std::string& _sId, std::int64_t _nAtUs)
	{
		domain::S_DOCUMENT Document;
		REQUIRE(_Fixture.Repo().GetDocument(_sId, &Document) == storage::E_REPO_RESULT::Ok);
		Document.nTrashedAtUs = _nAtUs;
		REQUIRE(_Fixture.Repo().UpdateDocument(Document) == storage::E_REPO_RESULT::Ok);
	}

	domain::S_CARD create_card(application::C_CARD_SERVICE& _Service, const std::string& _sDocumentId, const std::string& _sBody)
	{
		domain::S_CARD Card;
		REQUIRE(_Service.CreateCard(
			_sDocumentId, _sBody, domain::E_CAPTURE_OPERATION_SOURCE::Typing, std::nullopt, &Card)
			== application::E_CARD_SERVICE_RESULT::Ok);
		return(Card);
	}

	void soft_delete(application::C_CARD_SERVICE& _Service, const std::string& _sCardId)
	{
		domain::S_CARD Deleted;
		REQUIRE(_Service.SoftDelete(_sCardId, std::nullopt, false, std::nullopt, &Deleted)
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

	// 한 문장의 결과를 행마다 "타입:길이:바이트|" 로 직렬화한다.
	std::vector<std::string> query_rows(C_FIXTURE& _Fixture, const std::string& _sSql)
	{
		sqlite3_stmt* pStmt = nullptr;
		REQUIRE(::sqlite3_prepare_v2(_Fixture.Db().Handle(), _sSql.c_str(), -1, &pStmt, nullptr) == SQLITE_OK);
		std::vector<std::string> Rows;
		int nStep = 0;
		while ((nStep = ::sqlite3_step(pStmt)) == SQLITE_ROW)
		{
			std::string sRow;
			for (int i = 0; i < ::sqlite3_column_count(pStmt); ++i)
			{
				const int nType = ::sqlite3_column_type(pStmt, i);
				const void* pBytes = ::sqlite3_column_blob(pStmt, i);
				const int nSize = ::sqlite3_column_bytes(pStmt, i);
				sRow += std::to_string(nType) + ":" + std::to_string(nSize) + ":";
				if (pBytes != nullptr) { sRow.append(static_cast<const char*>(pBytes), static_cast<std::size_t>(nSize)); }
				sRow += "|";
			}
			Rows.push_back(sRow);
		}
		REQUIRE(nStep == SQLITE_DONE);
		::sqlite3_finalize(pStmt);
		return(Rows);
	}

	// sqlite_sequence 를 포함한 모든 테이블의 모든 행이다.
	std::vector<std::string> dump_all(C_FIXTURE& _Fixture)
	{
		sqlite3_stmt* pStmt = nullptr;
		REQUIRE(::sqlite3_prepare_v2(
			_Fixture.Db().Handle(), "SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY name",
			-1, &pStmt, nullptr) == SQLITE_OK);
		std::vector<std::string> Tables;
		while (::sqlite3_step(pStmt) == SQLITE_ROW)
		{
			Tables.push_back(reinterpret_cast<const char*>(::sqlite3_column_text(pStmt, 0)));
		}
		::sqlite3_finalize(pStmt);
		REQUIRE(std::find(Tables.begin(), Tables.end(), "sqlite_sequence") != Tables.end());

		std::vector<std::string> Dump;
		for (const std::string& sTable : Tables)
		{
			Dump.push_back("== " + sTable);
			std::vector<std::string> Rows = query_rows(_Fixture, "SELECT * FROM \"" + sTable + "\"");
			std::sort(Rows.begin(), Rows.end());
			Dump.insert(Dump.end(), Rows.begin(), Rows.end());
		}
		return(Dump);
	}

	// 삭제 순서의 모든 문장이 지울 행을 갖는 시드다. 대상 카드 "atom-parent-1" 은 휴지통이고
	// 분할 공유 사건, 결속, 초안, 화면 상태, 원문을 가진 입력 작업이 딸려 있다. 문서
	// "atom-doc" 도 휴지통이며 창 둘이 열고 있다.
	void seed_atomicity(C_FIXTURE& _Fixture)
	{
		create_document(_Fixture, "atom-doc");
		const auto Graph = legacy_graph_support::seed_legacy_graph(
			_Fixture.Db(), _Fixture.Repo(), "atom-doc", "atom", domain::E_LINEAGE_RELATION_TYPE::Split);
		const domain::S_CARD Parent = Graph.Parents[0];
		const domain::S_CARD Child = Graph.Children[0];
		REQUIRE(Parent.sCurrentRevisionId.has_value());

		execute(_Fixture,
			"UPDATE capture_operations SET original_text = 'secret text', original_hash = 'hash' "
			"WHERE id = 'atom-source-operation'");
		for (const domain::S_CARD& Card : { Parent, Child })
		{
			domain::S_FILE_BINDING Binding;
			Binding.sCardId    = Card.sId;
			Binding.sPath      = "C:\\Notes\\" + Card.sId + ".txt";
			Binding.sPathKey   = "c:\\notes\\" + Card.sId + ".txt";
			Binding.sEncoding  = "utf-8";
			Binding.nBoundAtUs = 1000;
			REQUIRE(_Fixture.Repo().UpsertFileBinding(Binding) == storage::E_REPO_RESULT::Ok);
		}
		domain::S_DRAFT Draft;
		Draft.sId             = "atom-draft";
		Draft.sDocumentId     = "atom-doc";
		Draft.sCardId         = Parent.sId;
		Draft.eDraftKind      = domain::E_DRAFT_KIND::Edit;
		Draft.sBaseRevisionId = Parent.sCurrentRevisionId;
		Draft.sDraftText      = "draft";
		Draft.sDraftHash      = storage::TextHash("draft");
		Draft.nUpdatedAtUs    = 30;
		REQUIRE(_Fixture.Repo().CreateDraft(Draft) == storage::E_REPO_RESULT::Ok);
		execute(_Fixture,
			"INSERT INTO document_ui_states(document_id, selected_card_id, list_scroll_position, sort_mode, "
			"editor_card_id, editor_base_revision_id, editor_cursor_qchar, updated_at_us) "
			"VALUES ('atom-doc', '" + Parent.sId + "', 3, 'position', '" + Parent.sId + "', '"
			+ *Parent.sCurrentRevisionId + "', 4, 1)");
		trash_document(_Fixture, "atom-doc", 10);
		execute(_Fixture,
			"INSERT INTO workspace_windows(window_id, open_document_ids_json, active_document_id, updated_at_us) "
			"VALUES ('window-1', '[\"atom-doc\"]', 'atom-doc', 1)");
		execute(_Fixture,
			"INSERT INTO workspace_windows(window_id, open_document_ids_json, active_document_id, updated_at_us) "
			"VALUES ('window-2', '[\"atom-doc\"]', NULL, 2)");
	}

	const char* const ATOM_CARD = "atom-parent-1";
	const char* const ATOM_DOCUMENT = "atom-doc";

	// 실패 트리거를 걸고 두 삭제가 Failed 이며 전 테이블이 그대로임을 본다. 카드와 문서의
	// 끝 문장이 서로 다른 테이블이라 트리거 대상을 둘로 받는다.
	void require_rollback_on_delete_failure(
		C_FIXTURE& _Fixture, const std::string& _sCardTriggerTable, const std::string& _sDocumentTriggerTable)
	{
		application::C_PURGE_SERVICE Purge(_Fixture.Db(), _Fixture.Repo(), fixed_clock(NOW_US));
		application::S_PURGE_RESULT Result;
		Result.sTargetId = "untouched";

		execute(_Fixture,
			"CREATE TRIGGER atom_fail BEFORE DELETE ON " + _sCardTriggerTable
			+ " BEGIN SELECT RAISE(ABORT, 'injected failure'); END");
		const std::vector<std::string> BeforeCard = dump_all(_Fixture);
		REQUIRE(Purge.PurgeCard(ATOM_CARD, 30, &Result) == application::E_PURGE_RESULT::Failed);
		REQUIRE(_Fixture.Db().LastError().find("injected failure") != std::string::npos);
		REQUIRE(dump_all(_Fixture) == BeforeCard);
		execute(_Fixture, "DROP TRIGGER atom_fail");

		execute(_Fixture,
			"CREATE TRIGGER atom_fail BEFORE DELETE ON " + _sDocumentTriggerTable
			+ " BEGIN SELECT RAISE(ABORT, 'injected failure'); END");
		const std::vector<std::string> BeforeDocument = dump_all(_Fixture);
		REQUIRE(Purge.PurgeDocument(ATOM_DOCUMENT, 30, &Result) == application::E_PURGE_RESULT::Failed);
		REQUIRE(_Fixture.Db().LastError().find("injected failure") != std::string::npos);
		REQUIRE(dump_all(_Fixture) == BeforeDocument);
		REQUIRE(Result.sTargetId == "untouched");
	}
}

// 대응 원본: tests/integration/test_file_binding_repository.py::test_document_purge_removes_every_binding_row_of_that_document
TEST_CASE("purge rolls back when the binding delete fails", "[store][storage]")
{
	C_FIXTURE Fixture("a9601");
	seed_atomicity(Fixture);
	require_rollback_on_delete_failure(Fixture, "card_file_bindings", "card_file_bindings");
}

// 대응 원본: tests/integration/test_purge_service.py::test_document_purge_cleans_workspace_ui_and_entire_graph
TEST_CASE("purge rolls back when the edit event delete fails", "[store][storage]")
{
	C_FIXTURE Fixture("a9602");
	seed_atomicity(Fixture);
	require_rollback_on_delete_failure(Fixture, "edit_events", "edit_events");
}

// 대응 원본: tests/integration/test_purge_service.py::test_document_purge_cleans_workspace_ui_and_entire_graph
TEST_CASE("purge rolls back when the final row delete fails", "[store][storage]")
{
	C_FIXTURE Fixture("a9603");
	seed_atomicity(Fixture);
	require_rollback_on_delete_failure(Fixture, "cards", "documents");
}

// 대응 원본: tests/integration/test_purge_service.py::test_document_purge_cleans_workspace_ui_and_entire_graph
TEST_CASE("purge refuses to nest and keeps the outer transaction", "[store][storage]")
{
	C_FIXTURE Fixture("a9604");
	seed_atomicity(Fixture);
	application::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), fixed_clock(NOW_US));
	application::S_PURGE_RESULT Result;

	storage::C_TRANSACTION Outer(Fixture.Db());
	REQUIRE(Outer.IsActive());
	execute(Fixture, "UPDATE documents SET title = 'outer write' WHERE id = 'atom-doc'");
	const std::vector<std::string> Before = dump_all(Fixture);

	REQUIRE(Purge.PurgeCard(ATOM_CARD, 30, &Result) == application::E_PURGE_RESULT::Failed);
	REQUIRE(Fixture.Db().LastError() == "중첩 트랜잭션은 지원하지 않습니다.");
	REQUIRE(Purge.PurgeDocument(ATOM_DOCUMENT, 30, &Result) == application::E_PURGE_RESULT::Failed);
	REQUIRE(Fixture.Db().LastError() == "중첩 트랜잭션은 지원하지 않습니다.");

	REQUIRE(::sqlite3_get_autocommit(Fixture.Db().Handle()) == 0);
	REQUIRE(dump_all(Fixture) == Before);
	REQUIRE(Outer.Commit());
	REQUIRE(scalar_int(Fixture, "SELECT COUNT(*) FROM documents WHERE title = 'outer write'") == 1);
}

// 대응 원본: tests/integration/test_purge_service.py::test_purge_rejects_active_or_unexpired_targets
TEST_CASE("purge retention boundary passes when equal and rejects one microsecond short", "[store][storage]")
{
	C_FIXTURE Fixture("a9605");
	create_document(Fixture, "keep-doc");
	create_document(Fixture, "bin-doc");
	domain::C_PARAGRAPH_PARSER Parser;
	application::C_CARD_SERVICE Service(
		Fixture.Db(), Fixture.Repo(), Parser, fixed_clock(10), sequential_ids("edge"));
	const domain::S_CARD Card = create_card(Service, "keep-doc", "body");
	soft_delete(Service, Card.sId);
	trash_document(Fixture, "bin-doc", 10);

	std::int64_t nNow = 10 + 30 * DAY_US - 1;
	application::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), [&nNow]() { return(nNow); });
	application::S_PURGE_RESULT Result;
	REQUIRE(Purge.PurgeCard(Card.sId, 30, &Result) == application::E_PURGE_RESULT::Invalid);
	REQUIRE(Fixture.Db().LastError().find("보존 기간") != std::string::npos);
	REQUIRE(Purge.PurgeDocument("bin-doc", 30, &Result) == application::E_PURGE_RESULT::Invalid);
	REQUIRE(Fixture.Db().LastError().find("보존 기간") != std::string::npos);

	++nNow;
	REQUIRE(Purge.PurgeCard(Card.sId, 30, &Result) == application::E_PURGE_RESULT::Ok);
	REQUIRE(Purge.PurgeDocument("bin-doc", 30, &Result) == application::E_PURGE_RESULT::Ok);
}

// 대응 원본: tests/integration/test_purge_service.py::test_purge_rejects_active_or_unexpired_targets
TEST_CASE("purge rejects negative retention days with a reason", "[store][storage]")
{
	C_FIXTURE Fixture("a9606");
	seed_atomicity(Fixture);
	int nClockCalls = 0;
	application::C_PURGE_SERVICE Purge(
		Fixture.Db(), Fixture.Repo(), [&nClockCalls]() { ++nClockCalls; return(NOW_US); });
	application::S_PURGE_RESULT Result;
	const std::vector<std::string> Before = dump_all(Fixture);

	REQUIRE(Purge.PurgeCard(ATOM_CARD, -1, &Result) == application::E_PURGE_RESULT::Invalid);
	REQUIRE(Fixture.Db().LastError() == "휴지통 보존 기간은 0일 이상이어야 합니다.");
	REQUIRE(Purge.PurgeDocument(ATOM_DOCUMENT, -1, &Result) == application::E_PURGE_RESULT::Invalid);
	REQUIRE(Fixture.Db().LastError() == "휴지통 보존 기간은 0일 이상이어야 합니다.");
	REQUIRE(nClockCalls == 0);
	REQUIRE(dump_all(Fixture) == Before);
}

// 대응 원본: tests/integration/test_purge_service.py::test_purge_rejects_active_or_unexpired_targets
TEST_CASE("purge treats huge retention days as not expired without overflow", "[store][storage]")
{
	C_FIXTURE Fixture("a9607");
	seed_atomicity(Fixture);
	application::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), fixed_clock(NOW_US));
	application::S_PURGE_RESULT Result;
	const std::vector<std::string> Before = dump_all(Fixture);
	constexpr std::int64_t HUGE_DAYS = (std::numeric_limits<std::int64_t>::max)();

	REQUIRE(Purge.PurgeCard(ATOM_CARD, HUGE_DAYS, &Result) == application::E_PURGE_RESULT::Invalid);
	REQUIRE(Fixture.Db().LastError().find("보존 기간") != std::string::npos);
	REQUIRE(Purge.PurgeDocument(ATOM_DOCUMENT, HUGE_DAYS, &Result) == application::E_PURGE_RESULT::Invalid);
	REQUIRE(Fixture.Db().LastError().find("보존 기간") != std::string::npos);
	REQUIRE(dump_all(Fixture) == Before);
}

// 대응 원본: tests/integration/test_purge_service.py::test_document_purge_cleans_workspace_ui_and_entire_graph
TEST_CASE("document purge rejects a malformed workspace row and rolls back everything", "[store][storage]")
{
	C_FIXTURE Fixture("a9608");
	seed_atomicity(Fixture);
	application::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), fixed_clock(NOW_US));

	struct S_VARIANT
	{
		const char* pszUpdate;
		const char* pszReason;   // nullptr 이면 사유를 대조하지 않는다(JSON 해석 실패).
	};
	const S_VARIANT Variants[] = {
		{ "UPDATE workspace_windows SET open_document_ids_json = 'not json', active_document_id = NULL "
		  "WHERE window_id = 'window-2'", nullptr },
		{ "UPDATE workspace_windows SET open_document_ids_json = '{}', active_document_id = NULL "
		  "WHERE window_id = 'window-2'", "workspace_windows의 열린 문서 목록 형식이 잘못되었습니다." },
		{ "UPDATE workspace_windows SET open_document_ids_json = '[]', active_document_id = 'atom-doc' "
		  "WHERE window_id = 'window-2'", "workspace_windows의 활성 문서가 열린 탭에 없습니다." },
	};
	for (const S_VARIANT& Variant : Variants)
	{
		execute(Fixture, Variant.pszUpdate);
		const std::vector<std::string> Before = dump_all(Fixture);
		application::S_PURGE_RESULT Result;
		Result.sTargetId = "untouched";

		INFO(Variant.pszUpdate);
		REQUIRE(Purge.PurgeDocument(ATOM_DOCUMENT, 30, &Result) == application::E_PURGE_RESULT::Invalid);
		if (Variant.pszReason != nullptr) { REQUIRE(Fixture.Db().LastError() == Variant.pszReason); }
		REQUIRE(dump_all(Fixture) == Before);
		REQUIRE(Result.sTargetId == "untouched");
	}
}

// 대응 원본: tests/integration/test_purge_service.py::test_card_purge_redacts_shared_operation_and_never_reuses_sequences
TEST_CASE("WTL-CAP-PD-014", "[store][storage][WTL-CAP-PD-014]")
{
	C_FIXTURE Fixture("cpd014");
	create_document(Fixture, "document");
	domain::C_PARAGRAPH_PARSER Parser;
	application::C_CARD_SERVICE Service(
		Fixture.Db(), Fixture.Repo(), Parser, fixed_clock(10), sequential_ids("seq"));
	const domain::S_CARD First  = create_card(Service, "document", "first");
	const domain::S_CARD Second = create_card(Service, "document", "second");
	const domain::S_CARD Third  = create_card(Service, "document", "third");
	REQUIRE(First.nCaptureSeq != Second.nCaptureSeq);
	REQUIRE(Second.nCaptureSeq != Third.nCaptureSeq);
	REQUIRE(First.nCaptureSeq != Third.nCaptureSeq);
	// 유일성은 엔진이 지킨다.
	REQUIRE_FALSE(Fixture.Db().Execute(
		"UPDATE cards SET capture_seq = " + std::to_string(First.nCaptureSeq)
		+ " WHERE id = '" + Second.sId + "'"));

	// 이동과 삭제를 거쳐도 번호는 그대로다.
	domain::S_CARD Stored;
	REQUIRE(Service.MoveCard(Third.sId, First.sId, &Stored) == application::E_CARD_SERVICE_RESULT::Ok);
	REQUIRE(Fixture.Repo().GetCard(Third.sId, &Stored) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Stored.nCaptureSeq == Third.nCaptureSeq);
	soft_delete(Service, Third.sId);
	REQUIRE(Fixture.Repo().GetCard(Third.sId, &Stored) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Stored.nCaptureSeq == Third.nCaptureSeq);

	// 가장 큰 번호의 카드를 지워도 그 번호는 다시 나오지 않는다.
	application::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), fixed_clock(NOW_US));
	application::S_PURGE_RESULT Result;
	REQUIRE(Purge.PurgeCard(Third.sId, 30, &Result) == application::E_PURGE_RESULT::Ok);
	const domain::S_CARD After = create_card(Service, "document", "after");
	REQUIRE(After.nCaptureSeq > Third.nCaptureSeq);
}

// 대응 원본: tests/integration/test_purge_service.py::test_card_purge_redacts_shared_operation_and_never_reuses_sequences
TEST_CASE("WTL-CAP-NC-025", "[store][storage][WTL-CAP-NC-025]")
{
	C_FIXTURE Fixture("cnc025");
	create_document(Fixture, "document");
	domain::C_PARAGRAPH_PARSER Parser;
	application::C_CARD_SERVICE Service(
		Fixture.Db(), Fixture.Repo(), Parser, fixed_clock(10), sequential_ids("split"));
	std::vector<domain::S_CARD> Cards;
	REQUIRE(Service.CreateCards(
		"document", "one\n\ntwo\n\nthree", domain::E_CAPTURE_OPERATION_SOURCE::Paste, true,
		std::nullopt, &Cards) == application::E_CARD_SERVICE_RESULT::Ok);
	REQUIRE(Cards.size() == 3);
	soft_delete(Service, Cards[0].sId);

	std::vector<domain::S_CARD> SiblingsBefore(2);
	std::vector<std::vector<domain::S_CARD_REVISION>> RevisionsBefore(2);
	for (std::size_t i = 0; i < 2; ++i)
	{
		REQUIRE(Fixture.Repo().GetCard(Cards[i + 1].sId, &SiblingsBefore[i]) == storage::E_REPO_RESULT::Ok);
		REQUIRE(Fixture.Repo().ListRevisions(Cards[i + 1].sId, &RevisionsBefore[i]) == storage::E_REPO_RESULT::Ok);
	}
	std::vector<domain::S_EDIT_EVENT> EventsBefore;
	REQUIRE(Fixture.Repo().ListEvents("document", &EventsBefore) == storage::E_REPO_RESULT::Ok);
	std::erase_if(EventsBefore, [&Cards](const domain::S_EDIT_EVENT& _Event) { return(_Event.sCardId == Cards[0].sId); });
	bool bAvailable = false;
	REQUIRE(Fixture.Repo().OperationReconstructionAvailable(Cards[1].sId, &bAvailable) == storage::E_REPO_RESULT::Ok);
	REQUIRE(bAvailable);

	application::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), fixed_clock(NOW_US));
	application::S_PURGE_RESULT Result;
	REQUIRE(Purge.PurgeCard(Cards[0].sId, 30, &Result) == application::E_PURGE_RESULT::Ok);

	// 남은 형제 카드, 리비전, 사건 순서, capture 순번은 그대로다.
	for (std::size_t i = 0; i < 2; ++i)
	{
		domain::S_CARD Stored;
		REQUIRE(Fixture.Repo().GetCard(Cards[i + 1].sId, &Stored) == storage::E_REPO_RESULT::Ok);
		REQUIRE(Stored == SiblingsBefore[i]);
		std::vector<domain::S_CARD_REVISION> Revisions;
		REQUIRE(Fixture.Repo().ListRevisions(Cards[i + 1].sId, &Revisions) == storage::E_REPO_RESULT::Ok);
		REQUIRE(Revisions == RevisionsBefore[i]);
	}
	std::vector<domain::S_EDIT_EVENT> EventsAfter;
	REQUIRE(Fixture.Repo().ListEvents("document", &EventsAfter) == storage::E_REPO_RESULT::Ok);
	REQUIRE(EventsAfter == EventsBefore);

	// 원문은 되살릴 수 없고 그 손실이 소거 시각으로 표시된다.
	REQUIRE(Fixture.Repo().OperationReconstructionAvailable(Cards[1].sId, &bAvailable) == storage::E_REPO_RESULT::Ok);
	REQUIRE_FALSE(bAvailable);
	domain::S_CAPTURE_OPERATION Operation;
	REQUIRE(Fixture.Repo().GetCaptureOperation(Cards[1].sOperationId, &Operation) == storage::E_REPO_RESULT::Ok);
	REQUIRE_FALSE(Operation.sOriginalText.has_value());
	REQUIRE(Operation.nOriginalRedactedAtUs == std::optional<std::int64_t>{ NOW_US });
}

// 대응 원본: tests/integration/test_purge_service.py::test_card_purge_redacts_shared_operation_and_never_reuses_sequences
TEST_CASE("WTL-CAP-NC-039", "[store][storage][WTL-CAP-NC-039]")
{
	C_FIXTURE Fixture("cnc039");
	create_document(Fixture, "document");
	create_document(Fixture, "bin-doc");
	domain::C_PARAGRAPH_PARSER Parser;
	application::C_CARD_SERVICE Service(
		Fixture.Db(), Fixture.Repo(), Parser, fixed_clock(10), sequential_ids("count"));
	const domain::S_CARD Kept = create_card(Service, "document", "kept");
	const domain::S_CARD Gone = create_card(Service, "document", "gone");
	const domain::S_CARD Binned = create_card(Service, "bin-doc", "binned");
	soft_delete(Service, Gone.sId);
	trash_document(Fixture, "bin-doc", 10);

	const std::string sCounters = "SELECT * FROM counters ORDER BY name";
	const std::string sSequence = "SELECT * FROM sqlite_sequence ORDER BY name";
	const std::vector<std::string> CountersBefore = query_rows(Fixture, sCounters);
	const std::vector<std::string> SequenceBefore = query_rows(Fixture, sSequence);
	const std::int64_t nMaxEventBefore = scalar_int(Fixture, "SELECT MAX(event_seq) FROM edit_events");

	application::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), fixed_clock(NOW_US));
	application::S_PURGE_RESULT Result;
	REQUIRE(Purge.PurgeCard(Gone.sId, 30, &Result) == application::E_PURGE_RESULT::Ok);
	REQUIRE(Purge.PurgeDocument("bin-doc", 30, &Result) == application::E_PURGE_RESULT::Ok);

	REQUIRE(query_rows(Fixture, sCounters) == CountersBefore);
	REQUIRE(query_rows(Fixture, sSequence) == SequenceBefore);
	const domain::S_CARD After = create_card(Service, "document", "after");
	REQUIRE(After.nCaptureSeq > Binned.nCaptureSeq);
	REQUIRE(After.nCaptureSeq > Gone.nCaptureSeq);
	REQUIRE(After.nCaptureSeq > Kept.nCaptureSeq);
	REQUIRE(scalar_int(Fixture, "SELECT MAX(event_seq) FROM edit_events") > nMaxEventBefore);
}
