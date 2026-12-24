#include "backup_test_support.h"
#include "draft_port_test_support.h"

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/first_input_capture.h"
#include "pynote/core/domain/paragraph_parser.h"

#include <algorithm>
#include <string>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 저장 계층에서 구현만 확인되고 단언이 없던 부분을 채운다. 창을 만들지 않는다.

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	namespace dt = draft_port_test;
	namespace bs = backup_support;

	std::string U(const char8_t* _pszText)
	{
		return reinterpret_cast<const char*>(_pszText);
	}

	// 기다리지 않는 다른 연결. 잠금 경합이 곧바로 결과 코드로 나온다. 외래키는 꺼진 기본 상태다.
	class C_OTHER_CONNECTION
	{
	public:
		explicit C_OTHER_CONNECTION(const std::string& _sPath)
		{
			REQUIRE(::sqlite3_open_v2(_sPath.c_str(), &m_pHandle, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
			::sqlite3_extended_result_codes(m_pHandle, 1);
		}
		~C_OTHER_CONNECTION() { ::sqlite3_close(m_pHandle); }
		C_OTHER_CONNECTION(const C_OTHER_CONNECTION&) = delete;
		C_OTHER_CONNECTION& operator=(const C_OTHER_CONNECTION&) = delete;

		int Execute(const std::string& _sSql)
		{
			return ::sqlite3_exec(m_pHandle, _sSql.c_str(), nullptr, nullptr, nullptr);
		}
		const char* Error() const { return ::sqlite3_errmsg(m_pHandle); }

	private:
		sqlite3* m_pHandle{ nullptr };
	};

	std::int64_t pragma_int(storage::C_DATABASE& _Database, const char* _pszSql)
	{
		sqlite3_stmt* pStmt = nullptr;
		REQUIRE(::sqlite3_prepare_v2(_Database.Handle(), _pszSql, -1, &pStmt, nullptr) == SQLITE_OK);
		REQUIRE(::sqlite3_step(pStmt) == SQLITE_ROW);
		const std::int64_t nValue = ::sqlite3_column_int64(pStmt, 0);
		::sqlite3_finalize(pStmt);
		return nValue;
	}

	std::string pragma_text(storage::C_DATABASE& _Database, const char* _pszSql)
	{
		sqlite3_stmt* pStmt = nullptr;
		REQUIRE(::sqlite3_prepare_v2(_Database.Handle(), _pszSql, -1, &pStmt, nullptr) == SQLITE_OK);
		REQUIRE(::sqlite3_step(pStmt) == SQLITE_ROW);
		const std::string sValue(reinterpret_cast<const char*>(::sqlite3_column_text(pStmt, 0)));
		::sqlite3_finalize(pStmt);
		return sValue;
	}

	// 새로 열리는 모든 연결에 거는 SQLite 공개 훅. 제품 코드에 시험용 이음매를 더하지 않고
	// 연결을 관찰하거나 고장을 넣는다. 범위를 벗어나면 해제한다.
	class C_AUTO_EXTENSION
	{
	public:
		using Entry = int (*)(sqlite3*, char**, const struct sqlite3_api_routines*);
		explicit C_AUTO_EXTENSION(Entry _pEntry)
			: m_pEntry(reinterpret_cast<void (*)(void)>(_pEntry))
		{
			REQUIRE(::sqlite3_auto_extension(m_pEntry) == SQLITE_OK);
		}
		~C_AUTO_EXTENSION() { ::sqlite3_cancel_auto_extension(m_pEntry); }
		C_AUTO_EXTENSION(const C_AUTO_EXTENSION&) = delete;
		C_AUTO_EXTENSION& operator=(const C_AUTO_EXTENSION&) = delete;

	private:
		void (*m_pEntry)(void);
	};

	// foreign_keys 를 켜는 문장만 조용히 무시한다. 되읽기는 그대로라 기본값 0 이 보인다.
	int ignore_foreign_keys_on(void*, int _nAction, const char* _pszName, const char* _pszValue,
		const char*, const char*)
	{
		if (_nAction == SQLITE_PRAGMA && _pszName != nullptr && _pszValue != nullptr
			&& ::sqlite3_stricmp(_pszName, "foreign_keys") == 0)
		{
			return SQLITE_IGNORE;
		}
		return SQLITE_OK;
	}

	int install_foreign_key_fault(sqlite3* _pConnection, char**, const struct sqlite3_api_routines*)
	{
		return ::sqlite3_set_authorizer(_pConnection, &ignore_foreign_keys_on, nullptr);
	}

	std::vector<int> g_OpenedReadOnly;

	int record_read_only(sqlite3* _pConnection, char**, const struct sqlite3_api_routines*)
	{
		g_OpenedReadOnly.push_back(::sqlite3_db_readonly(_pConnection, "main"));
		return SQLITE_OK;
	}

	struct S_RESERVATION_PROBE
	{
		sqlite3* pSaving{ nullptr };
		C_OTHER_CONNECTION* pOther{ nullptr };
		int nRereads{ 0 };
		int nOtherWrite{ SQLITE_OK };
	};

	// 저장 연결이 트랜잭션 안에서 카드를 읽기 시작하는 순간에 다른 연결의 쓰기를 시도한다.
	int on_statement(unsigned, void* _pContext, void* _pStatement, void*)
	{
		auto* pProbe = static_cast<S_RESERVATION_PROBE*>(_pContext);
		const char* pszSql = ::sqlite3_sql(static_cast<sqlite3_stmt*>(_pStatement));
		if (pszSql != nullptr && ::sqlite3_get_autocommit(pProbe->pSaving) == 0
			&& std::string(pszSql).find("FROM cards WHERE id") != std::string::npos
			&& ++pProbe->nRereads == 1)
		{
			pProbe->nOtherWrite = pProbe->pOther->Execute("UPDATE cards SET updated_at_us = updated_at_us");
		}
		return 0;
	}

	std::unique_ptr<app::C_DRAFT_COORDINATOR> coordinator(dt::Store& _Store, const std::string& _sDraftId)
	{
		dt::Options options;
		options.wall = [] { return std::int64_t{ 3000 }; };
		options.ids = dt::FixedId(_sDraftId);
		return dt::MakeCoordinator(_Store.drafts, options);
	}

	app::C_SAVE_COORDINATOR saver(dt::Store& _Store, app::C_DRAFT_COORDINATOR& _Drafts,
		const std::string& _sPrefix)
	{
		return app::C_SAVE_COORDINATOR(_Store.database, _Store.repositories, _Drafts,
			[] { return std::int64_t{ 4000 }; }, dt::Ids(_sPrefix));
	}
}

// 대응 원본: 없음. 원본 database.py 의 transaction() 은 BEGIN IMMEDIATE 이고 save_coordinator.py 는
// 그 안에서 카드를 다시 읽지만, 순서를 관찰하는 원본 시험이 없어 pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-PD-002 the save transaction holds the write reservation before it rereads the card", "[finish3-store][WTL-CAP-PD-002][WTL-CAP-PD-003]")
{
	dt::Store store;
	const auto card = dt::CreateCard(store.repositories, 1, "committed", "doc");
	const std::string sPath = store.path().string();
	C_OTHER_CONNECTION Other(sPath);

	// 아무 문장도 실행하지 않은 트랜잭션이 이미 쓰기 예약을 쥐고 있어야 한다.
	{
		storage::C_TRANSACTION Transaction(store.database);
		REQUIRE(Transaction.IsActive());
		const int nOtherBegin = Other.Execute("BEGIN IMMEDIATE");
		CHECK(nOtherBegin == SQLITE_BUSY);
		if (nOtherBegin == SQLITE_OK) { (void)Other.Execute("ROLLBACK"); }
	}
	REQUIRE(Other.Execute("BEGIN IMMEDIATE") == SQLITE_OK);
	REQUIRE(Other.Execute("ROLLBACK") == SQLITE_OK);

	// 실제 저장 경로: 다시 읽는 순간에는 다른 연결이 그 행을 바꿀 수 없다.
	auto drafts = coordinator(store, "draft-1");
	REQUIRE(drafts->OpenCard(card).Session);
	drafts->UpdateSession("draft-1", "edited", 6);
	auto Saver = saver(store, *drafts, "save");

	S_RESERVATION_PROBE Probe;
	Probe.pSaving = store.database.Handle();
	Probe.pOther = &Other;
	REQUIRE(::sqlite3_trace_v2(Probe.pSaving, SQLITE_TRACE_STMT, &on_statement, &Probe) == SQLITE_OK);
	const auto result = Saver.Save("draft-1");
	::sqlite3_trace_v2(store.database.Handle(), 0, nullptr, nullptr);

	REQUIRE(Probe.nRereads >= 1);
	CHECK(Probe.nOtherWrite == SQLITE_BUSY);
	CHECK(result.eOutcome == app::E_SAVE_OUTCOME::Saved);
}

// 대응 원본: 없음. database.py 의 _open 은 foreign_keys 가 켜지지 않으면 연결을 닫고 예외를 올린다.
// 그 갈래를 만드는 원본 시험이 없어 pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-PD-004 opening refuses to continue when foreign keys do not turn on", "[finish3-store][WTL-CAP-PD-004]")
{
	dt::TempDirectory directory;
	const std::string sPath = (directory.Path() / "fk.db").string();
	storage::C_DATABASE Database;
	{
		const C_AUTO_EXTENSION Fault(&install_foreign_key_fault);
		CHECK_FALSE(Database.Open(sPath));
		CHECK_FALSE(Database.IsOpen());
		const std::string sError = Database.LastError();
		INFO(sError);
		CHECK(sError.find("PRAGMA foreign_keys") != std::string::npos);
		CHECK(sError.ends_with(" 0"));
	}
	// 고장을 걷으면 같은 파일이 열린다.
	CHECK(Database.Open(sPath));
}

// 대응 원본: 없음. database.py 의 _open 은 journal_mode 반환값이 wal 이 아니면 거절한다. 그 갈래를
// 만드는 원본 시험이 없어 pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-PD-005 opening refuses a database that cannot switch to WAL", "[finish3-store][WTL-CAP-PD-005]")
{
	storage::C_DATABASE Database;
	CHECK_FALSE(Database.Open(":memory:"));
	CHECK_FALSE(Database.IsOpen());
	const std::string sError = Database.LastError();
	INFO(sError);
	CHECK(sError.find("journal_mode") != std::string::npos);
	CHECK(sError.ends_with("memory"));
}

// 대응 원본: 없음. 제약은 migrations 의 CHECK 선언이고 값 영역별로 위반을 시험하는 원본 케이스가
// 없어 pytest node ID 는 존재하지 않는다(source 네 열은 PLAN-W1-0007 이 본다).
TEST_CASE("WTL-CAP-PD-008 the schema rejects out of range policy and kind values", "[finish3-store][WTL-CAP-PD-008]")
{
	const bs::C_TEMP_TREE Tree("finish3_checks");
	const std::string sPath = Tree.Child("checks.sqlite3");
	bs::seed_database(sPath);
	C_OTHER_CONNECTION Raw(sPath);

	// $ 자리에 위반 값을 넣으면 CHECK 로 거절되고 허용 값을 넣으면 통과해야 한다.
	struct S_CASE { const char* pszSql; const char* pszBad; const char* pszGood; };
	const S_CASE Cases[] = {
		{ "UPDATE schema_version SET id = $", "2", "1" },
		{ "UPDATE schema_version SET version = $", "-1", "0" },
		{ "UPDATE capture_operations SET split_policy = $", "'other'", "'keep'" },
		{ "INSERT INTO drafts VALUES ('d', 'document-1', NULL, $, NULL, 't', 'h', 0, 1)", "'other'", "'new'" },
		{ "INSERT INTO card_lineage VALUES ('card-0', 'card-1', 1, $)", "'other'", "'split'" },
		{ "INSERT INTO document_ui_states (document_id, list_scroll_position, sort_mode, updated_at_us)"
			" VALUES ('document-1', 0, $, 1)", "'other'", "'recency'" },
		{ "UPDATE data_policy_settings SET id = $", "2", "1" },
		{ "UPDATE data_policy_settings SET draft_idle_ms = $", "-1", "0" },
		{ "UPDATE data_policy_settings SET split_policy = $", "'other'", "'split_by_blank_line'" },
		{ "UPDATE data_policy_settings SET preview_lines = $", "0", "1" },
		{ "UPDATE data_policy_settings SET backup_interval_hours = $", "0", "0.5" },
		{ "UPDATE data_policy_settings SET trash_retention_days = $", "-1", "0" },
		{ "INSERT INTO card_file_bindings (card_id, path, path_key, encoding, bom, newline, trailing_newline,"
			" bound_at_us) VALUES ('card-0', 'p', 'k0', 'utf-8', $, 'lf', 0, 1)", "2", "1" },
		{ "INSERT INTO card_file_bindings (card_id, path, path_key, encoding, bom, newline, trailing_newline,"
			" bound_at_us) VALUES ('card-1', 'p', 'k1', 'utf-8', 0, $, 0, 1)", "'other'", "'crlf'" },
		{ "INSERT INTO card_file_bindings (card_id, path, path_key, encoding, bom, newline, trailing_newline,"
			" bound_at_us) VALUES ('card-2', 'p', 'k2', 'utf-8', 0, 'cr', $, 1)", "2", "1" },
	};
	for (const S_CASE& Case : Cases)
	{
		const std::string sTemplate = Case.pszSql;
		const auto nMark = sTemplate.find('$');
		REQUIRE(nMark != std::string::npos);
		const auto with = [&sTemplate, nMark](const char* _pszValue) {
			return sTemplate.substr(0, nMark) + _pszValue + sTemplate.substr(nMark + 1);
		};
		INFO(sTemplate);
		CHECK(Raw.Execute(with(Case.pszBad)) == SQLITE_CONSTRAINT_CHECK);
		const int nGood = Raw.Execute(with(Case.pszGood));
		INFO(Raw.Error());
		CHECK(nGood == SQLITE_OK);
	}
}

// 대응 원본: 없음. backup.py 의 _validate_card_revision_integrity 와 _validate_capture_operations 가
// 모든 리비전과 작업 원문의 해시를 다시 계산하지만 두 갈래를 망가뜨리는 원본 시험이 없어
// pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-PD-021 inspection recomputes hashes of old revisions and of operations", "[finish3-store][WTL-CAP-PD-021]")
{
	const bs::C_TEMP_TREE Tree("finish3_hashes");
	pynote::platform::C_WIN32_FILE_SYSTEM FileSystem;
	storage::C_BACKUP_SERVICE Service(FileSystem);
	storage::S_BACKUP_INSPECTION Inspection;

	const std::string sRevision = Tree.Child("revision.sqlite3");
	bs::seed_database(sRevision);
	bs::execute_sql(sRevision,
		"INSERT INTO card_revisions (id, card_id, event_seq, parent_revision_id, body, body_hash, source,"
		" created_at_us) SELECT 'revision-old', card_id, event_seq, NULL, body, body_hash, source, created_at_us"
		" FROM card_revisions WHERE id = 'revision-2'");
	REQUIRE(Service.Inspect(sRevision, &Inspection) == storage::E_BACKUP_RESULT::Ok);
	bs::execute_sql(sRevision, "UPDATE card_revisions SET body_hash = 'deadbeef' WHERE id = 'revision-old'");
	REQUIRE(Service.Inspect(sRevision, &Inspection) == storage::E_BACKUP_RESULT::Integrity);
	CHECK(Service.LastError().find("리비전 revision-old의 SHA-256") != std::string::npos);

	const std::string sOperation = Tree.Child("operation.sqlite3");
	bs::seed_database(sOperation);
	bs::execute_sql(sOperation, "UPDATE capture_operations SET original_hash = 'deadbeef' WHERE id = 'operation-1'");
	REQUIRE(Service.Inspect(sOperation, &Inspection) == storage::E_BACKUP_RESULT::Integrity);
	CHECK(Service.LastError().find("입력 작업 operation-1의 SHA-256") != std::string::npos);
}

// 대응 원본: 없음. draft_coordinator.py 는 비상 JSON 사본을 쓰기만 하고 recovery_candidates 는 DB 초안만
// 읽는다. 부재를 확인하는 원본 시험이 없어 pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-PD-025 recovery never reads the emergency JSON copies", "[finish3-store][WTL-CAP-PD-025]")
{
	dt::Store store;
	const auto card = dt::CreateCard(store.repositories, 1, "committed", "doc");
	const auto directory = store.directory.Path() / "recovery";
	const auto Writer = app::MakeFileDraftEmergencyWriter(directory);
	REQUIRE(Writer({ "emergency-edit", card.sDocumentId, card.sId, card.sCurrentRevisionId,
		"emergency edit text", 3, 9000 }));
	REQUIRE(Writer({ "emergency-new", card.sDocumentId, std::nullopt, std::nullopt,
		"emergency new text", 3, 9000 }));
	const std::string sEdit = dt::ReadFile(directory / "emergency-edit.json");
	const std::string sNew = dt::ReadFile(directory / "emergency-new.json");
	REQUIRE(sEdit.find("emergency edit text") != std::string::npos);

	dt::Options options;
	options.emergency = Writer;
	auto drafts = dt::MakeCoordinator(store.drafts, options);
	const auto Candidates = drafts->RecoveryCandidates(std::nullopt);
	REQUIRE(Candidates.eOutcome == app::E_DRAFT_OUTCOME::Ok);
	CHECK(Candidates.Candidates.empty());
	const auto Edit = drafts->OpenCard(card, app::E_DRAFT_DISPOSITION::Recover);
	REQUIRE(Edit.Session);
	CHECK(Edit.Session->sText == card.sBody);
	CHECK_FALSE(Edit.Session->bDirty);
	const auto New = drafts->OpenNew(card.sDocumentId);
	REQUIRE(New.Session);
	CHECK(New.Session->sText.empty());
	CHECK(dt::QueryRowCount(store.database, "SELECT id FROM drafts") == 0);
	// 사본은 지우거나 바꾸지 않는다.
	CHECK(dt::ReadFile(directory / "emergency-edit.json") == sEdit);
	CHECK(dt::ReadFile(directory / "emergency-new.json") == sNew);
}

// 대응 원본: 없음. backup.py 의 _open_read_only 는 mode=ro 로 열지만 그것을 관찰하는 원본 시험이 없어
// pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-PD-032 inspection opens the backup read only", "[finish3-store][WTL-CAP-PD-032]")
{
	const bs::C_TEMP_TREE Tree("finish3_readonly");
	const std::string sPath = Tree.Child("inspect.sqlite3");
	bs::seed_database(sPath);
	pynote::platform::C_WIN32_FILE_SYSTEM FileSystem;
	storage::C_BACKUP_SERVICE Service(FileSystem);
	storage::S_BACKUP_INSPECTION Inspection;

	const C_AUTO_EXTENSION Probe(&record_read_only);
	g_OpenedReadOnly.clear();
	REQUIRE(Service.Inspect(sPath, &Inspection) == storage::E_BACKUP_RESULT::Ok);
	CHECK(g_OpenedReadOnly == std::vector<int>{ 1 });
	// 같은 훅이 쓰기 연결은 0 으로 본다.
	g_OpenedReadOnly.clear();
	storage::C_DATABASE Database;
	REQUIRE(Database.Open(sPath));
	CHECK(g_OpenedReadOnly == std::vector<int>{ 0 });
}

// 대응 원본: 없음. database.py 는 synchronous 를 정하지 않는다. 기대값은
// tools/gates/check_connection_parity.py 가 파이썬 연결에서 잰 실효값이며 pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-PD-040 a connection keeps the same effective settings as the original", "[finish3-store][WTL-CAP-PD-040]")
{
	dt::TempDirectory directory;
	storage::C_DATABASE Database;
	REQUIRE(Database.Open((directory.Path() / "settings.db").string()));
	CHECK(pragma_int(Database, "PRAGMA synchronous") == 2);
	CHECK(pragma_text(Database, "PRAGMA journal_mode") == "wal");
	CHECK(pragma_int(Database, "PRAGMA foreign_keys") == 1);
	CHECK(pragma_int(Database, "PRAGMA page_size") == 4096);
	CHECK(pragma_text(Database, "PRAGMA encoding") == "UTF-8");
	CHECK(pragma_int(Database, "PRAGMA auto_vacuum") == 0);
	CHECK(pragma_int(Database, "PRAGMA temp_store") == 0);
}

// 대응 원본: 없음. repositories.py 의 search_documents 와 search_cards 는 deleted_at_us IS NULL 로
// 거르지만 삭제 뒤 검색을 보는 원본 시험이 없어 pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-NC-037 a deleted card disappears from search until it is restored", "[finish3-store][WTL-CAP-NC-037]")
{
	dt::Store store;
	(void)dt::CreateDocument(store.repositories, "document-1", "title", 1000);
	domain::C_PARAGRAPH_PARSER Parser;
	app::C_CARD_SERVICE Cards(store.database, store.repositories, Parser,
		[] { return std::int64_t{ 2000 }; }, dt::Ids("id"));
	domain::S_CARD Card;
	REQUIRE(Cards.CreateCard("document-1", "needle", domain::E_CAPTURE_OPERATION_SOURCE::Typing,
		std::nullopt, &Card) == app::E_CARD_SERVICE_RESULT::Ok);

	const auto found = [&store](std::size_t _nExpected) {
		std::vector<domain::S_CARD> Found;
		REQUIRE(store.repositories.SearchCards("needle", std::nullopt, &Found) == storage::E_REPO_RESULT::Ok);
		CHECK(Found.size() == _nExpected);
		REQUIRE(store.repositories.SearchCards("needle", std::string("document-1"), &Found) == storage::E_REPO_RESULT::Ok);
		CHECK(Found.size() == _nExpected);
		std::vector<domain::S_DOCUMENT> Documents;
		REQUIRE(store.repositories.SearchDocuments("needle", &Documents) == storage::E_REPO_RESULT::Ok);
		CHECK(Documents.size() == _nExpected);
	};
	found(1);
	domain::S_CARD Out;
	REQUIRE(Cards.SoftDelete(Card.sId, std::nullopt, false, std::nullopt, &Out) == app::E_CARD_SERVICE_RESULT::Ok);
	found(0);
	REQUIRE(Cards.RestoreCard(Card.sId, &Out) == app::E_CARD_SERVICE_RESULT::Ok);
	found(1);
}

// 대응 원본: tests/integration/test_history_service.py::test_restore_makes_existing_draft_stale_and_save_stops_with_comparison
// (원본은 살아 있는 세션으로 본다. 복구한 낡은 초안을 저장하는 원본 시험은 없어 같은 판정을 복구 경로에서
// 단언한다. 결과는 원본 코드를 임시 DB 로 돌려 대조했다.)
TEST_CASE("WTL-CAP-NC-018 saving a recovered draft with an old base stops with a conflict and keeps both texts", "[finish3-store][WTL-CAP-NC-018]")
{
	dt::Store store;
	const auto card = dt::CreateCard(store.repositories, 1, "committed", "doc");
	{
		auto stale = coordinator(store, "draft-stale");
		auto newer = coordinator(store, "draft-newer");
		REQUIRE(stale->OpenCard(card).Session);
		REQUIRE(newer->OpenCard(card).Session);
		newer->UpdateSession("draft-newer", "newer committed", 5);
		auto Saver = saver(store, *newer, "newer");
		REQUIRE(Saver.Save("draft-newer").eOutcome == app::E_SAVE_OUTCOME::Saved);
		stale->UpdateSession("draft-stale", "old draft", 3);
		REQUIRE(stale->ProtectNow("draft-stale").eOutcome == app::E_DRAFT_OUTCOME::Ok);
	}
	const auto current = dt::StoredCard(store.repositories, card.sId);
	REQUIRE(current.sBody == "newer committed");

	// 시작 복구(목록 -> 처분)와 창의 카드 열기 복구는 다른 진입점이라 둘 다 새 프로세스처럼 본다.
	for (const bool bThroughCandidate : { true, false })
	{
		INFO(bThroughCandidate);
		auto drafts = coordinator(store, "unused");
		const auto Candidates = drafts->RecoveryCandidates(std::nullopt);
		REQUIRE(Candidates.Candidates.size() == 1);
		CHECK(Candidates.Candidates[0].sCommittedText == "newer committed");
		const auto Opened = bThroughCandidate
			? drafts->ResolveCandidate("draft-stale", app::E_DRAFT_DISPOSITION::Recover)
			: drafts->OpenCard(current, app::E_DRAFT_DISPOSITION::Recover);
		REQUIRE(Opened.Session);
		CHECK(Opened.Session->sText == "old draft");
		CHECK(Opened.Session->sBaseRevisionId == card.sCurrentRevisionId);

		auto Saver = saver(store, *drafts, "recovered");
		const auto result = Saver.Save("draft-stale");
		REQUIRE(result.eOutcome == app::E_SAVE_OUTCOME::Conflict);
		REQUIRE(result.Conflict);
		CHECK(result.Conflict->sCommittedText == "newer committed");
		CHECK(result.Conflict->sDraftText == "old draft");
		CHECK(dt::StoredCard(store.repositories, card.sId) == current);
		CHECK(dt::Revisions(store.repositories, card.sId).size() == 2);
		const auto Kept = dt::StoredDraft(store.repositories, "draft-stale");
		REQUIRE(Kept);
		CHECK(Kept->sDraftText == "old draft");
		CHECK(Kept->sBaseRevisionId == card.sCurrentRevisionId);
	}
}

// 대응 원본: 없음. card_editor.py 의 첫 입력은 본문 전체로 create_cards(split=False) 를 부르지만 빈 줄이
// 든 첫 입력을 보는 원본 시험이 없어 pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-FI-081 a first input with blank lines becomes exactly one unsplit card", "[finish3-store][WTL-CAP-FI-081]")
{
	dt::Store store;
	(void)dt::CreateDocument(store.repositories, "document-1", "title", 1000);
	REQUIRE(store.database.Execute(
		"UPDATE data_policy_settings SET split_policy = 'split_by_blank_line' WHERE id = 1"));
	domain::C_PARAGRAPH_PARSER Parser;
	app::C_CARD_SERVICE Service(store.database, store.repositories, Parser,
		[] { return std::int64_t{ 2000 }; }, dt::Ids("id"));
	domain::C_CARD_LIST_PROJECTION Projection;
	app::C_FIRST_INPUT_CAPTURE Capture(Service, Projection, "document-1");

	const std::string sText = U(u8"첫 문단\n\n둘째 문단\n \n\n셋째 문단\n");
	const auto result = Capture.OnMeaningfulInsertion(sText, domain::E_CAPTURE_OPERATION_SOURCE::Paste);
	REQUIRE(result.eEffect == app::E_FIRST_INPUT_EFFECT::ConnectCreatedCard);

	std::vector<domain::S_CARD> Cards;
	REQUIRE(store.repositories.ListCards("document-1", &Cards) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Cards.size() == 1);
	CHECK(Cards[0].sBody == sText);
	domain::S_CAPTURE_OPERATION Operation;
	REQUIRE(store.repositories.GetCaptureOperation(Cards[0].sOperationId, &Operation) == storage::E_REPO_RESULT::Ok);
	CHECK(Operation.eSplitPolicy == domain::E_SPLIT_POLICY::Keep);
	// 분리하지 않은 입력은 원본처럼 작업에 원문을 따로 남기지 않는다.
	CHECK_FALSE(Operation.sOriginalText.has_value());
}
