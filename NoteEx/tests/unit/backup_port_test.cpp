#include "backup_test_support.h"
#include "legacy_split_graph_support.h"

#include "pynote/core/application/card_service.h"
#include "pynote/core/domain/paragraph_parser.h"

#include <process.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 파이썬 원본 tests/integration/test_backup.py 와 test_legacy_split_graph.py 의 백업 시험 이식이다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain      = pynote::core::domain;
	namespace storage     = pynote::core::storage;
	namespace platform    = pynote::platform;

	using backup_support::C_TEMP_TREE;
	using backup_support::C_PROBE_FILE_SYSTEM;
	using backup_support::read_bytes;
	using backup_support::u8s;
	using backup_support::write_bytes;

	// 프로세스마다 다른 임시 트리 이름이다.
	std::string unique_name(const std::string& _sName)
	{
		return(_sName + "_" + std::to_string(::_getpid()));
	}

	// 최신 스키마까지 올린 연결이다. 파이썬 Database(path) 의 자리다.
	void open_latest(storage::C_DATABASE& _Database, const std::string& _sPath)
	{
		const bool bExisting = std::filesystem::exists(_sPath);
		REQUIRE(_Database.Open(_sPath));
		storage::C_MIGRATION_RUNNER Runner;
		Runner.SetExistingDatabase(bExisting, _sPath);
		REQUIRE(Runner.Run(_Database) == storage::E_MIGRATE_RESULT::Ok);
	}

	// 질의 결과 전체를 열 타입과 바이트까지 담아 옮긴다. 파이썬의 tuple(row) 비교 자리다.
	std::vector<std::string> dump_rows(sqlite3* _pConnection, const std::string& _sSql)
	{
		sqlite3_stmt* pStmt = nullptr;
		REQUIRE(::sqlite3_prepare_v2(_pConnection, _sSql.c_str(), -1, &pStmt, nullptr) == SQLITE_OK);

		std::vector<std::string> Rows;
		int nStep = 0;
		while ((nStep = ::sqlite3_step(pStmt)) == SQLITE_ROW)
		{
			std::string sRow;
			for (int i = 0; i < ::sqlite3_column_count(pStmt); ++i)
			{
				const int nType = ::sqlite3_column_type(pStmt, i);
				const void* pData = ::sqlite3_column_blob(pStmt, i);
				const int nSize = ::sqlite3_column_bytes(pStmt, i);
				sRow += std::to_string(nType) + ":" + std::to_string(nSize) + ":";
				if (pData != nullptr)
				{
					sRow.append(static_cast<const char*>(pData), static_cast<std::size_t>(nSize));
				}
				sRow += "|";
			}
			Rows.push_back(sRow);
		}
		REQUIRE(nStep == SQLITE_DONE);
		::sqlite3_finalize(pStmt);
		return(Rows);
	}

	// 원본 _content_snapshot. 연결을 반드시 닫는다 - 남은 핸들이 있으면 Windows 가 교체를 거부한다.
	std::vector<std::vector<std::string>> content_snapshot(const std::string& _sPath)
	{
		sqlite3* pConnection = nullptr;
		REQUIRE(::sqlite3_open_v2(_sPath.c_str(), &pConnection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
		std::vector<std::vector<std::string>> Snapshot;
		Snapshot.push_back(dump_rows(pConnection, "SELECT * FROM cards ORDER BY capture_seq"));
		Snapshot.push_back(dump_rows(pConnection, "SELECT * FROM card_revisions ORDER BY event_seq"));
		Snapshot.push_back(dump_rows(pConnection, "SELECT * FROM counters ORDER BY name"));
		REQUIRE(::sqlite3_close(pConnection) == SQLITE_OK);
		return(Snapshot);
	}

	application::IdFactory sequential_ids(const std::string& _sPrefix)
	{
		auto pNumber = std::make_shared<int>(0);
		return([pNumber, _sPrefix]() { return(_sPrefix + std::to_string((*pNumber)++)); });
	}

	// 원본 _seed_database. 문서 하나와 CardService 분할 저장으로 만든 카드 두 장이다.
	void seed_service_database(const std::string& _sPath)
	{
		storage::C_DATABASE Database;
		open_latest(Database, _sPath);
		storage::C_REPOSITORIES Repositories(Database);

		domain::S_DOCUMENT Document;
		Document.sId          = "document-1";
		Document.sTitle       = u8s(u8"백업 문서");
		Document.nCreatedAtUs = 1;
		Document.nUpdatedAtUs = 1;
		REQUIRE(Repositories.CreateDocument(Document) == storage::E_REPO_RESULT::Ok);

		domain::C_PARAGRAPH_PARSER Parser;
		application::C_CARD_SERVICE Service(
			Database, Repositories, Parser,
			[]() { return(std::int64_t{ 20 }); },
			sequential_ids("id-"));
		std::vector<domain::S_CARD> Created;
		REQUIRE(Service.CreateCards(
			"document-1", u8s(u8"첫 카드\n\n둘째 카드"), domain::E_CAPTURE_OPERATION_SOURCE::Import,
			true, std::nullopt, &Created) == application::E_CARD_SERVICE_RESULT::Ok);
		REQUIRE(Created.size() == 2);
	}

	bool has_temporary_file(const std::string& _sDirectory)
	{
		for (const auto& Entry : std::filesystem::directory_iterator(_sDirectory))
		{
			if (Entry.path().extension() == ".tmp") { return(true); }
		}
		return(false);
	}

	// 저장한 순서대로 값을 돌려주는 시계다. 파이썬 iter(...).__next__ 의 자리다.
	template <typename T_VALUE>
	struct S_SCRIPTED
	{
		std::vector<T_VALUE> Values;
		std::size_t          nIndex{ 0 };

		T_VALUE Next()
		{
			REQUIRE(nIndex < Values.size());
			return(Values[nIndex++]);
		}
	};
}

// 대응 원본: tests/integration/test_backup.py::test_backup_restore_round_trip_preserves_cards_revisions_and_sequences
TEST_CASE("PLAN-W1-0001 backup restore round trip preserves cards revisions and sequences", "[store][storage][PLAN-W1-0001]")
{
	C_TEMP_TREE               Tree(unique_name("p0001"));
	C_PROBE_FILE_SYSTEM       FileSystem;
	storage::C_BACKUP_SERVICE Service(FileSystem);

	const std::string sDatabase = Tree.Child("pynote.sqlite3");
	const std::string sBackup   = Tree.Child("backup.sqlite3");
	seed_service_database(sDatabase);
	const auto Expected = content_snapshot(sDatabase);

	storage::S_BACKUP_INSPECTION Inspection;
	REQUIRE(Service.Create(sDatabase, sBackup, &Inspection) == storage::E_BACKUP_RESULT::Ok);

	{
		storage::C_DATABASE Database;
		open_latest(Database, sDatabase);
		storage::C_REPOSITORIES Repositories(Database);
		domain::C_PARAGRAPH_PARSER Parser;
		application::C_CARD_SERVICE Cards(
			Database, Repositories, Parser,
			[]() { return(std::int64_t{ 30 }); },
			sequential_ids("after-"));
		domain::S_CARD Card;
		REQUIRE(Cards.CreateCard(
			"document-1", u8s(u8"백업 뒤 변경"), domain::E_CAPTURE_OPERATION_SOURCE::Typing,
			std::nullopt, &Card) == application::E_CARD_SERVICE_RESULT::Ok);
	}
	// 복원 전에 실제로 달라졌어야 아래 동치가 뜻을 갖는다.
	REQUIRE(content_snapshot(sDatabase) != Expected);

	storage::S_BACKUP_INSPECTION Restored;
	REQUIRE(Service.Restore(sBackup, sDatabase, true, &Restored) == storage::E_BACKUP_RESULT::Ok);

	REQUIRE(content_snapshot(sDatabase) == Expected);
	// 성공 경로에서도 임시 본체와 비켜두기 예약 파일이 남지 않는다.
	REQUIRE_FALSE(has_temporary_file(Tree.Utf8()));
}

// 대응 원본: tests/integration/test_backup.py::test_backup_restore_preserves_existing_extended_whitespace_card_exactly
TEST_CASE("PLAN-W1-0002 backup restore preserves existing extended whitespace card exactly", "[store][storage][PLAN-W1-0002]")
{
	C_TEMP_TREE               Tree(unique_name("p0002"));
	C_PROBE_FILE_SYSTEM       FileSystem;
	storage::C_BACKUP_SERVICE Service(FileSystem);

	const std::string sDatabase = Tree.Child("pynote.sqlite3");
	const std::string sBackup   = Tree.Child("backup.sqlite3");
	const std::string sBody     = "\v\f";
	const char*       TABLES[]  = { "cards", "card_revisions", "capture_operations", "edit_events" };

	domain::S_DOCUMENT Document;
	Document.sId          = "existing-whitespace-document";
	Document.sTitle       = u8s(u8"기존 공백 카드");
	Document.nCreatedAtUs = 1;
	Document.nUpdatedAtUs = 1;

	std::vector<std::vector<std::string>> BeforeRows;
	std::vector<std::vector<std::string>> BeforeBodyBytes;
	std::vector<std::string>              BeforeDeletedAt;
	std::vector<domain::S_EDIT_EVENT>     BeforeEvents;
	{
		storage::C_DATABASE Database;
		open_latest(Database, sDatabase);
		storage::C_REPOSITORIES Repositories(Database);
		REQUIRE(Repositories.CreateDocument(Document) == storage::E_REPO_RESULT::Ok);

		domain::S_NEW_CAPTURE_OPERATION Operation;
		Operation.sId          = "existing-whitespace-operation";
		Operation.sDocumentId  = Document.sId;
		Operation.eSource      = domain::E_CAPTURE_OPERATION_SOURCE::Typing;
		Operation.eSplitPolicy = domain::E_SPLIT_POLICY::Keep;
		Operation.nCreatedAtUs = 2000;

		domain::S_NEW_CARD NewCard;
		NewCard.sId             = "existing-whitespace-card";
		NewCard.sRevisionId     = "existing-whitespace-revision";
		NewCard.sEventId        = "existing-whitespace-event";
		NewCard.nPositionKey    = 1024;
		NewCard.sBody           = sBody;
		NewCard.eCardSource     = domain::E_CARD_SOURCE::Typing;
		NewCard.eEventSource    = domain::E_EVENT_SOURCE::Typing;
		NewCard.eRevisionSource = domain::E_REVISION_SOURCE::Edit;
		NewCard.nCreatedAtUs    = 2000;

		std::vector<domain::S_CARD> Created;
		REQUIRE(Repositories.CreateCards(Operation, { NewCard }, &Created) == storage::E_REPO_RESULT::Ok);
		REQUIRE(Created.size() == 1);

		for (const char* pszTable : TABLES)
		{
			BeforeRows.push_back(dump_rows(Database.Handle(),
				std::string("SELECT * FROM ") + pszTable + " ORDER BY rowid"));
		}
		BeforeBodyBytes.push_back(dump_rows(Database.Handle(),
			"SELECT id, CAST(body AS BLOB) FROM cards ORDER BY capture_seq"));
		BeforeBodyBytes.push_back(dump_rows(Database.Handle(),
			"SELECT id, CAST(body AS BLOB) FROM card_revisions ORDER BY event_seq"));
		BeforeDeletedAt = dump_rows(Database.Handle(),
			"SELECT id, deleted_at_us FROM cards ORDER BY capture_seq");
		REQUIRE(Repositories.ListEvents(Document.sId, &BeforeEvents) == storage::E_REPO_RESULT::Ok);
		REQUIRE(Created[0].sBody == sBody);
		REQUIRE_FALSE(Created[0].nDeletedAtUs.has_value());
	}

	storage::S_BACKUP_INSPECTION Inspection;
	REQUIRE(Service.Create(sDatabase, sBackup, &Inspection) == storage::E_BACKUP_RESULT::Ok);
	REQUIRE(Service.Restore(sBackup, sDatabase, true, &Inspection) == storage::E_BACKUP_RESULT::Ok);

	std::vector<std::vector<std::string>> AfterRows;
	std::vector<std::vector<std::string>> AfterBodyBytes;
	std::vector<std::string>              AfterDeletedAt;
	std::vector<domain::S_EDIT_EVENT>     AfterEvents;
	{
		storage::C_DATABASE Database;
		open_latest(Database, sDatabase);
		storage::C_REPOSITORIES Repositories(Database);
		for (const char* pszTable : TABLES)
		{
			AfterRows.push_back(dump_rows(Database.Handle(),
				std::string("SELECT * FROM ") + pszTable + " ORDER BY rowid"));
		}
		AfterBodyBytes.push_back(dump_rows(Database.Handle(),
			"SELECT id, CAST(body AS BLOB) FROM cards ORDER BY capture_seq"));
		AfterBodyBytes.push_back(dump_rows(Database.Handle(),
			"SELECT id, CAST(body AS BLOB) FROM card_revisions ORDER BY event_seq"));
		AfterDeletedAt = dump_rows(Database.Handle(),
			"SELECT id, deleted_at_us FROM cards ORDER BY capture_seq");
		REQUIRE(Repositories.ListEvents(Document.sId, &AfterEvents) == storage::E_REPO_RESULT::Ok);
	}

	REQUIRE(AfterRows == BeforeRows);
	REQUIRE(AfterBodyBytes == BeforeBodyBytes);
	REQUIRE(AfterDeletedAt == BeforeDeletedAt);
	REQUIRE(AfterEvents == BeforeEvents);
}

// 대응 원본: tests/integration/test_backup.py::test_corrupt_backup_is_rejected_before_destination_changes
TEST_CASE("PLAN-W1-0003 corrupt backup is rejected before destination changes", "[store][storage][PLAN-W1-0003]")
{
	C_TEMP_TREE               Tree(unique_name("p0003"));
	C_PROBE_FILE_SYSTEM       FileSystem;
	storage::C_BACKUP_SERVICE Service(FileSystem);

	const std::string sBackup      = Tree.Child("broken.sqlite3");
	const std::string sDestination = Tree.Child("live.sqlite3");
	write_bytes(sBackup, "not sqlite");
	write_bytes(sDestination, "keep me");

	storage::S_BACKUP_INSPECTION Inspection;
	REQUIRE(Service.Restore(sBackup, sDestination, true, &Inspection)
		== storage::E_BACKUP_RESULT::Integrity);

	REQUIRE(read_bytes(sDestination) == "keep me");
}

// 대응 원본: tests/integration/test_backup.py::test_automatic_backup_obeys_interval_and_quick_check_period
TEST_CASE("PLAN-W1-0004 automatic backup obeys interval and quick check period", "[store][storage][PLAN-W1-0004]")
{
	C_TEMP_TREE               Tree(unique_name("p0004"));
	platform::C_WIN32_FILE_SYSTEM FileSystem;
	storage::C_BACKUP_SERVICE Service(FileSystem);

	const std::string sDatabase = Tree.Child("pynote.sqlite3");
	seed_service_database(sDatabase);

	// 2026-01-01T00:00:00Z 와 그 1시간, 25시간 뒤다.
	const std::int64_t HOUR_US = 3600LL * 1000000LL;
	const std::int64_t NOW_US = 1767225600LL * 1000000LL;
	S_SCRIPTED<std::int64_t> Times{ { NOW_US, NOW_US + HOUR_US, NOW_US + 25 * HOUR_US } };

	storage::C_AUTOMATIC_BACKUP_MANAGER Manager(
		Service, FileSystem, sDatabase, Tree.Child("backups"), 24.0,
		[&Times]() { return(Times.Next()); });
	REQUIRE(Manager.IsValid());

	bool        bFirst = false;
	bool        bSecond = false;
	bool        bThird = false;
	std::string sFirst;
	std::string sSecond;
	std::string sThird;
	REQUIRE(Manager.RunIfDue(false, &bFirst, &sFirst) == storage::E_BACKUP_RESULT::Ok);
	REQUIRE(Manager.RunIfDue(false, &bSecond, &sSecond) == storage::E_BACKUP_RESULT::Ok);
	REQUIRE(Manager.RunIfDue(false, &bThird, &sThird) == storage::E_BACKUP_RESULT::Ok);

	REQUIRE(bFirst);
	REQUIRE_FALSE(bSecond);
	REQUIRE(bThird);
	REQUIRE_FALSE(sFirst.empty());
	REQUIRE(sSecond.empty());
	REQUIRE_FALSE(sThird.empty());

	sqlite3* pConnection = nullptr;
	REQUIRE(::sqlite3_open_v2(sDatabase.c_str(), &pConnection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
	{
		S_SCRIPTED<double> Ticks{ { 0.0, 1.0, 3601.0 } };
		storage::C_PERIODIC_QUICK_CHECK Checker(pConnection, 1.0, [&Ticks]() { return(Ticks.Next()); });
		REQUIRE(Checker.IsValid());
		REQUIRE(Checker.RunIfDue(false) == storage::E_QUICK_CHECK_RESULT::Passed);
		REQUIRE(Checker.RunIfDue(false) == storage::E_QUICK_CHECK_RESULT::Skipped);
		REQUIRE(Checker.RunIfDue(false) == storage::E_QUICK_CHECK_RESULT::Passed);
	}
	REQUIRE(::sqlite3_close(pConnection) == SQLITE_OK);
}

// 대응 원본: tests/integration/test_legacy_split_graph.py::test_backup_validator_accepts_legacy_split_and_merge_graphs
TEST_CASE("PLAN-W1-0008 backup validator accepts legacy split and merge graphs", "[store][storage][PLAN-W1-0008]")
{
	C_TEMP_TREE               Tree(unique_name("p0008"));
	C_PROBE_FILE_SYSTEM       FileSystem;
	storage::C_BACKUP_SERVICE Service(FileSystem);

	const std::string sDatabase = Tree.Child("pynote-test.sqlite3");
	storage::C_DATABASE Database;
	open_latest(Database, sDatabase);
	storage::C_REPOSITORIES Repositories(Database);

	for (const char* pszDocumentId : { "legacy-backup-split", "legacy-backup-merge" })
	{
		domain::S_DOCUMENT Document;
		Document.sId          = pszDocumentId;
		Document.sTitle       = u8s(u8"legacy graph 검증");
		Document.nCreatedAtUs = 1;
		Document.nUpdatedAtUs = 1;
		REQUIRE(Repositories.CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
	}
	legacy_graph_support::seed_legacy_graph(
		Database, Repositories, "legacy-backup-split", "backup-split",
		domain::E_LINEAGE_RELATION_TYPE::Split);
	legacy_graph_support::seed_legacy_graph(
		Database, Repositories, "legacy-backup-merge", "backup-merge",
		domain::E_LINEAGE_RELATION_TYPE::Merge);
	const std::string sBackup = Tree.Child("legacy-graphs.sqlite3");

	storage::S_BACKUP_INSPECTION Created;
	REQUIRE(Service.Create(sDatabase, sBackup, &Created) == storage::E_BACKUP_RESULT::Ok);
	storage::S_BACKUP_INSPECTION Inspected;
	REQUIRE(Service.Inspect(sBackup, &Inspected) == storage::E_BACKUP_RESULT::Ok);

	REQUIRE(Created.nSchemaVersion == Inspected.nSchemaVersion);
	REQUIRE(Inspected.sPath == sBackup);
}
