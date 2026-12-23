#include "backup_test_support.h"

#include "pynote/core/application/card_service.h"
#include "pynote/core/domain/paragraph_parser.h"

#include <process.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 파이썬 원본 tests/integration/test_purge_service.py::test_card_soft_delete_is_recoverable 의 이식이다.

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
}

// 대응 원본: tests/integration/test_purge_service.py::test_card_soft_delete_is_recoverable
TEST_CASE("PLAN-W1-0014 card soft delete is recoverable", "[store][storage][PLAN-W1-0014]")
{
	C_FIXTURE Fixture("p0014");
	domain::S_DOCUMENT Document;
	Document.sId          = "document";
	Document.sTitle       = u8s(u8"purge 검증");
	Document.nCreatedAtUs = 1;
	Document.nUpdatedAtUs = 1;
	REQUIRE(Fixture.Repo().CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
	// 원본은 기본 시계와 UUID 를 쓴다. 호출마다 달라지는 주입기로 대신한다.
	auto pTime = std::make_shared<std::int64_t>(1000);
	auto pNumber = std::make_shared<int>(0);
	domain::C_PARAGRAPH_PARSER Parser;
	application::C_CARD_SERVICE Service(
		Fixture.Db(), Fixture.Repo(), Parser,
		[pTime]() { return(++(*pTime)); },
		[pNumber]() { return("restore-" + std::to_string(++(*pNumber))); });
	domain::S_CARD First;
	REQUIRE(Service.CreateCard(
		Document.sId, u8s(u8"첫 카드"), domain::E_CAPTURE_OPERATION_SOURCE::Typing, std::nullopt, &First)
		== application::E_CARD_SERVICE_RESULT::Ok);
	domain::S_CARD Second;
	REQUIRE(Service.CreateCard(
		Document.sId, u8s(u8"둘째 카드"), domain::E_CAPTURE_OPERATION_SOURCE::Typing, std::nullopt, &Second)
		== application::E_CARD_SERVICE_RESULT::Ok);

	domain::S_CARD Deleted;
	REQUIRE(Service.SoftDelete(First.sId, std::nullopt, false, std::nullopt, &Deleted)
		== application::E_CARD_SERVICE_RESULT::Ok);
	domain::S_CARD Restored;
	REQUIRE(Service.RestoreCard(First.sId, &Restored) == application::E_CARD_SERVICE_RESULT::Ok);

	REQUIRE_FALSE(Restored.nDeletedAtUs.has_value());
	REQUIRE(Restored.nPositionKey < Second.nPositionKey);
	domain::S_CARD Stored;
	REQUIRE(Fixture.Repo().GetCard(First.sId, &Stored) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Stored == Restored);
	sqlite3_stmt* pStmt = nullptr;
	REQUIRE(::sqlite3_prepare_v2(Fixture.Db().Handle(), "PRAGMA foreign_key_check", -1, &pStmt, nullptr) == SQLITE_OK);
	REQUIRE(::sqlite3_step(pStmt) == SQLITE_DONE);
	::sqlite3_finalize(pStmt);
}
