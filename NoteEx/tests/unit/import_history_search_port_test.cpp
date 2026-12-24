#include "backup_test_support.h"
#include "legacy_split_graph_support.h"

#include "pynote/core/application/history_service.h"
#include "pynote/core/domain/events.h"

#include <process.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 파이썬 원본 tests/integration/test_legacy_split_graph.py 의 이력 시험과
// test_purge_service.py 의 LIKE 검색 시험 이식이다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain      = pynote::core::domain;
	namespace storage     = pynote::core::storage;

	using backup_support::C_TEMP_TREE;
	using backup_support::u8s;

	class C_FIXTURE
	{
	public:
		explicit C_FIXTURE(const std::string& _sName)
			: m_Tree(_sName + "_" + std::to_string(::_getpid())),
			  m_sPath(m_Tree.Child("pynote-test.sqlite3")),
			  m_Repositories(m_Database)
		{
			REQUIRE(m_Database.Open(m_sPath));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, m_sPath);
			REQUIRE(Runner.Run(m_Database) == storage::E_MIGRATE_RESULT::Ok);
		}

		void Document(const std::string& _sId, const std::string& _sTitle)
		{
			domain::S_DOCUMENT Document;
			Document.sId = _sId;
			Document.sTitle = _sTitle;
			Document.nCreatedAtUs = 1;
			Document.nUpdatedAtUs = 1;
			REQUIRE(m_Repositories.CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
		}

		storage::C_DATABASE& Db() { return(m_Database); }
		storage::C_REPOSITORIES& Repo() { return(m_Repositories); }

	private:
		C_TEMP_TREE m_Tree;
		std::string m_sPath;
		storage::C_DATABASE m_Database;
		storage::C_REPOSITORIES m_Repositories;
	};

	void execute(storage::C_DATABASE& _Database, const std::string& _sSql)
	{
		REQUIRE(::sqlite3_exec(_Database.Handle(), _sSql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
	}
}

TEST_CASE("PLAN-W7-0019 history displays legacy split graph without service", "[store][storage][PLAN-W7-0019]")
{
	C_FIXTURE Fixture("w70019");
	Fixture.Document("legacy-history", u8s(u8"legacy graph 검증"));
	const auto Graph = legacy_graph_support::seed_legacy_graph(Fixture.Db(), Fixture.Repo(),
		"legacy-history", "history-split", domain::E_LINEAGE_RELATION_TYPE::Split);
	application::C_HISTORY_SERVICE History(Fixture.Db(), Fixture.Repo(),
		[]() { return(std::int64_t{ 5000 }); }, []() { return(std::string("unused")); });

	std::vector<domain::S_CARD_REVISION> Revisions;
	REQUIRE(History.ListCardRevisions(Graph.Children.at(0).sId, &Revisions) == application::E_HISTORY_RESULT::Ok);
	std::vector<std::string> Bodies;
	for (const auto& Revision : Revisions) { Bodies.push_back(Revision.sBody); }
	REQUIRE(Bodies == std::vector<std::string>{ u8s(u8"민감 A") });

	std::vector<domain::S_EDIT_EVENT> Events;
	REQUIRE(History.ListDocumentEvents("legacy-history", &Events) == application::E_HISTORY_RESULT::Ok);
	REQUIRE(std::find(Events.begin(), Events.end(), Graph.TransformationEvent) != Events.end());
	REQUIRE(std::any_of(Events.begin(), Events.end(),
		[](const domain::S_EDIT_EVENT& _Event) { return(_Event.eEventType == domain::E_EVENT_TYPE::Split); }));

	std::vector<domain::S_CARD_LINEAGE> Lineage;
	REQUIRE(Fixture.Repo().ListLineageForCard(Graph.Children.at(0).sId, &Lineage) == storage::E_REPO_RESULT::Ok);
	REQUIRE_FALSE(Lineage.empty());
}

TEST_CASE("PLAN-W7-0020 like search matches titles and card bodies at 10000 cards", "[store][storage][PLAN-W7-0020]")
{
	C_FIXTURE Fixture("w70020");
	Fixture.Document("search-target", u8s(u8"purge 검증"));
	Fixture.Document("other", u8s(u8"purge 검증"));

	storage::C_TRANSACTION Transaction(Fixture.Db());
	REQUIRE(Transaction.IsActive());
	execute(Fixture.Db(),
		"INSERT INTO capture_operations(id, document_id, source, split_policy, original_text,"
		" original_hash, original_redacted_at_us, created_at_us)"
		" VALUES ('bulk-operation', 'search-target', 'system', 'keep', NULL, NULL, NULL, 1000)");
	sqlite3_stmt* pStatement = nullptr;
	REQUIRE(::sqlite3_prepare_v2(Fixture.Db().Handle(),
		"INSERT INTO cards(id, document_id, operation_id, position_key, capture_seq,"
		" created_at_us, updated_at_us, source, body, body_hash, current_revision_id, deleted_at_us)"
		" VALUES (?, ?, 'bulk-operation', ?, ?, 1000, 1000, 'system', ?, '', NULL, NULL)",
		-1, &pStatement, nullptr) == SQLITE_OK);
	for (int nIndex = 0; nIndex < 10000; ++nIndex)
	{
		const std::string sId = "bulk-" + std::to_string(nIndex);
		const std::string sBody = nIndex == 9999
			? u8s(u8"검색 바늘") : u8s(u8"카드 ") + std::to_string(nIndex);
		::sqlite3_bind_text(pStatement, 1, sId.c_str(), -1, SQLITE_TRANSIENT);
		::sqlite3_bind_text(pStatement, 2, "search-target", -1, SQLITE_STATIC);
		::sqlite3_bind_int64(pStatement, 3, static_cast<std::int64_t>(nIndex + 1) * 1024);
		::sqlite3_bind_int64(pStatement, 4, nIndex + 1);
		::sqlite3_bind_text(pStatement, 5, sBody.c_str(), -1, SQLITE_TRANSIENT);
		REQUIRE(::sqlite3_step(pStatement) == SQLITE_DONE);
		REQUIRE(::sqlite3_reset(pStatement) == SQLITE_OK);
	}
	::sqlite3_finalize(pStatement);
	REQUIRE(Transaction.Commit());

	const auto Started = std::chrono::steady_clock::now();
	std::vector<domain::S_CARD> Cards;
	REQUIRE(Fixture.Repo().SearchCards(u8s(u8"검색 바늘"), std::optional<std::string>("search-target"), &Cards)
		== storage::E_REPO_RESULT::Ok);
	const auto Elapsed = std::chrono::steady_clock::now() - Started;

	std::vector<std::string> Ids;
	for (const auto& Card : Cards) { Ids.push_back(Card.sId); }
	REQUIRE(Ids == std::vector<std::string>{ "bulk-9999" });
	const auto contains = [](const std::vector<domain::S_DOCUMENT>& _Documents, const std::string& _sId)
	{
		return(std::any_of(_Documents.begin(), _Documents.end(),
			[&_sId](const domain::S_DOCUMENT& _Document) { return(_Document.sId == _sId); }));
	};
	std::vector<domain::S_DOCUMENT> Documents;
	REQUIRE(Fixture.Repo().SearchDocuments(u8s(u8"검색 바늘"), &Documents) == storage::E_REPO_RESULT::Ok);
	REQUIRE(contains(Documents, "search-target"));
	REQUIRE_FALSE(contains(Documents, "other"));
	REQUIRE(Fixture.Repo().SearchDocuments(u8s(u8"purge 검증"), &Documents) == storage::E_REPO_RESULT::Ok);
	REQUIRE(contains(Documents, "other"));
	REQUIRE(Elapsed < std::chrono::seconds(5));
}
