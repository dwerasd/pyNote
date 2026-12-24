#include "backup_test_support.h"

#include "pynote/core/domain/events.h"

#include <process.h>

#include <cstdint>
#include <regex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 파이썬 원본 tests/integration/test_database.py 의 시험 이식이다.

namespace
{
	namespace domain  = pynote::core::domain;
	namespace storage = pynote::core::storage;

	using backup_support::C_TEMP_TREE;

	// 최신 스키마까지 올린 새 데이터베이스다. 파이썬 Database(path) 의 자리다.
	class C_NEW_DATABASE
	{
	public:
		explicit C_NEW_DATABASE(const std::string& _sName)
			: m_Tree(_sName + "_" + std::to_string(::_getpid()))
		{
			const std::string sPath = m_Tree.Child("pynote-test.sqlite3");
			REQUIRE(m_Database.Open(sPath));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, sPath);
			REQUIRE(Runner.Run(m_Database) == storage::E_MIGRATE_RESULT::Ok);
		}

		storage::C_DATABASE& Db() { return(m_Database); }

		// 한 질의의 첫 열을 문자열로 전부 읽는다. _sBind 는 첫 번째 ? 에 묶는다.
		std::vector<std::string> Column(const char* _pszSql, const std::string& _sBind = std::string())
		{
			sqlite3_stmt* pStmt = nullptr;
			REQUIRE(::sqlite3_prepare_v2(m_Database.Handle(), _pszSql, -1, &pStmt, nullptr) == SQLITE_OK);
			if (::sqlite3_bind_parameter_count(pStmt) > 0)
			{
				REQUIRE(::sqlite3_bind_text(
					pStmt, 1, _sBind.c_str(), static_cast<int>(_sBind.size()), SQLITE_TRANSIENT) == SQLITE_OK);
			}
			std::vector<std::string> Values;
			int nStep = 0;
			while ((nStep = ::sqlite3_step(pStmt)) == SQLITE_ROW)
			{
				const unsigned char* pText = ::sqlite3_column_text(pStmt, 0);
				Values.emplace_back(pText != nullptr ? reinterpret_cast<const char*>(pText) : "");
			}
			REQUIRE(nStep == SQLITE_DONE);
			::sqlite3_finalize(pStmt);
			return(Values);
		}

		std::string Scalar(const char* _pszSql)
		{
			const std::vector<std::string> Values = this->Column(_pszSql);
			REQUIRE_FALSE(Values.empty());
			return(Values.front());
		}

	private:
		C_TEMP_TREE         m_Tree;
		storage::C_DATABASE m_Database;
	};

	// 원본 EXPECTED_TABLES.
	const std::set<std::string> EXPECTED_TABLES = {
		"documents",
		"capture_operations",
		"cards",
		"card_revisions",
		"drafts",
		"edit_events",
		"card_lineage",
		"counters",
		"workspace_windows",
		"document_ui_states",
		"data_policy_settings",
	};

	// 원본 EXPECTED_SOURCES.
	const std::vector<std::pair<std::string, std::set<std::string>>> EXPECTED_SOURCES = {
		{ "capture_operations", { "typing", "paste", "import", "mixed", "split", "merge", "system" } },
		{ "cards", { "typing", "paste", "import", "mixed", "restore", "split", "merge", "system" } },
		{ "card_revisions", { "edit", "restore", "split", "merge" } },
		{ "edit_events", { "typing", "paste", "import", "mixed", "edit", "restore", "system" } },
	};

	const std::set<std::string>& expected_sources(const std::string& _sTable)
	{
		for (const auto& Entry : EXPECTED_SOURCES)
		{
			if (Entry.first == _sTable) { return(Entry.second); }
		}
		FAIL("unknown table " << _sTable);
		return(EXPECTED_SOURCES.front().second);
	}

	// 원본 _source_check_values. 스키마 문장에서 source CHECK 의 값 목록을 꺼낸다.
	std::set<std::string> source_check_values(C_NEW_DATABASE& _Database, const std::string& _sTable)
	{
		const std::vector<std::string> Sql = _Database.Column(
			"SELECT sql FROM sqlite_master WHERE type = 'table' AND name = ?", _sTable);
		REQUIRE(Sql.size() == 1);

		const std::regex Pattern(
			R"(source\s+TEXT\s+NOT\s+NULL\s+CHECK\s*\(\s*source\s+IN\s*\(([\s\S]*?)\)\s*\))",
			std::regex::ECMAScript | std::regex::icase);
		std::smatch Match;
		REQUIRE(std::regex_search(Sql.front(), Match, Pattern));

		const std::string sList = Match[1].str();
		const std::regex Quoted("'([^']+)'");
		std::set<std::string> Values;
		for (std::sregex_iterator It(sList.begin(), sList.end(), Quoted), End; It != End; ++It)
		{
			Values.insert((*It)[1].str());
		}
		return(Values);
	}

	// 열거형 값을 0 부터 훑어 저장 철자 전체를 모은다. 표에 없는 값의 ToText 는 빈 문자열이다.
	template <typename T_ENUM>
	std::set<std::string> enum_spellings()
	{
		std::set<std::string> Values;
		for (int i = 0; i < 64; ++i)
		{
			const std::string_view sText = domain::ToText(static_cast<T_ENUM>(i));
			if (!sText.empty()) { Values.emplace(sText); }
		}
		return(Values);
	}

	// 기대 철자가 전부 열거형으로 되읽히고 같은 철자로 돌아오는지 본다(반대 방향).
	template <typename T_ENUM>
	void require_round_trip(const std::set<std::string>& _Expected)
	{
		for (const std::string& sText : _Expected)
		{
			T_ENUM eValue{};
			INFO(sText);
			REQUIRE(domain::FromText(sText, &eValue));
			REQUIRE(std::string(domain::ToText(eValue)) == sText);
		}
	}
}

// 대응 원본: tests/integration/test_database.py::test_new_v0_database_migrates_to_latest
TEST_CASE("PLAN-W1-0006 new v0 database migrates to latest", "[store][storage][PLAN-W1-0006][WTL-CAP-PD-001]")
{
	C_NEW_DATABASE Database("p0006");

	REQUIRE(Database.Db().SchemaVersion() == storage::migrations::LatestSchemaVersion());

	const std::vector<std::string> Rows = Database.Column(
		"SELECT name FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%'");
	const std::set<std::string> Tables(Rows.begin(), Rows.end());
	for (const std::string& sTable : EXPECTED_TABLES)
	{
		INFO(sTable);
		REQUIRE(Tables.count(sTable) == 1);
	}

	REQUIRE(Database.Scalar("PRAGMA foreign_keys") == "1");
	REQUIRE(Database.Scalar("PRAGMA journal_mode") == "wal");
	REQUIRE(Database.Scalar("SELECT next_value FROM counters WHERE name = 'capture'") == "1");
	REQUIRE(Database.Scalar("SELECT preview_lines FROM data_policy_settings WHERE id = 1") == "3");
}

// 대응 원본: tests/integration/test_database.py::test_source_checks_and_domain_enums_match_data_model
TEST_CASE("PLAN-W1-0007 source checks and domain enums match data model", "[store][storage][PLAN-W1-0007][WTL-CAP-PD-008]")
{
	C_NEW_DATABASE Database("p0007");

	for (const auto& Entry : EXPECTED_SOURCES)
	{
		INFO(Entry.first);
		REQUIRE(source_check_values(Database, Entry.first) == Entry.second);
	}

	REQUIRE(enum_spellings<domain::E_CAPTURE_OPERATION_SOURCE>() == expected_sources("capture_operations"));
	REQUIRE(enum_spellings<domain::E_CARD_SOURCE>() == expected_sources("cards"));
	REQUIRE(enum_spellings<domain::E_REVISION_SOURCE>() == expected_sources("card_revisions"));
	REQUIRE(enum_spellings<domain::E_EVENT_SOURCE>() == expected_sources("edit_events"));

	require_round_trip<domain::E_CAPTURE_OPERATION_SOURCE>(expected_sources("capture_operations"));
	require_round_trip<domain::E_CARD_SOURCE>(expected_sources("cards"));
	require_round_trip<domain::E_REVISION_SOURCE>(expected_sources("card_revisions"));
	require_round_trip<domain::E_EVENT_SOURCE>(expected_sources("edit_events"));
}
