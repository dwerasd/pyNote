#include "backup_test_support.h"

#include "pynote/core/domain/events.h"

#include <process.h>

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 파이썬 원본 tests/integration/test_repositories.py 와 test_file_binding_repository.py 의 시험 이식이다.

namespace
{
	namespace domain  = pynote::core::domain;
	namespace storage = pynote::core::storage;

	using backup_support::C_TEMP_TREE;
	using backup_support::u8s;

	// 최신 스키마 데이터베이스와 저장소 한 벌이다. conftest 의 database/repositories 픽스처 자리다.
	class C_FIXTURE
	{
	public:
		explicit C_FIXTURE(const std::string& _sName)
			: m_Tree(_sName + "_" + std::to_string(::_getpid()))
			, m_Repositories(m_Database)
		{
			const std::string sPath = m_Tree.Child("pynote-test.sqlite3");
			REQUIRE(m_Database.Open(sPath));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, sPath);
			REQUIRE(Runner.Run(m_Database) == storage::E_MIGRATE_RESULT::Ok);
		}

		storage::C_DATABASE&     Db() { return(m_Database); }
		storage::C_REPOSITORIES& Repo() { return(m_Repositories); }

		std::int64_t Count(const std::string& _sTable)
		{
			sqlite3_stmt* pStmt = nullptr;
			const std::string sSql = "SELECT COUNT(*) FROM " + _sTable;
			REQUIRE(::sqlite3_prepare_v2(m_Database.Handle(), sSql.c_str(), -1, &pStmt, nullptr) == SQLITE_OK);
			REQUIRE(::sqlite3_step(pStmt) == SQLITE_ROW);
			const std::int64_t nCount = ::sqlite3_column_int64(pStmt, 0);
			::sqlite3_finalize(pStmt);
			return(nCount);
		}

		std::int64_t CaptureCounter()
		{
			std::int64_t nValue = 0;
			REQUIRE(m_Repositories.GetCounter("capture", &nValue) == storage::E_REPO_RESULT::Ok);
			return(nValue);
		}

	private:
		C_TEMP_TREE             m_Tree;
		storage::C_DATABASE     m_Database;
		storage::C_REPOSITORIES m_Repositories;
	};

	bool contains(const std::string& _sText, const std::string& _sNeedle)
	{
		return(_sText.find(_sNeedle) != std::string::npos);
	}

	// 원본 _create_document.
	domain::S_DOCUMENT create_document(C_FIXTURE& _Fixture)
	{
		domain::S_DOCUMENT Document;
		Document.sId          = "document-1";
		Document.sTitle       = u8s(u8"테스트 문서");
		Document.nCreatedAtUs = 1000;
		Document.nUpdatedAtUs = 1000;
		REQUIRE(_Fixture.Repo().CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
		return(Document);
	}

	// 원본 _operation.
	domain::S_NEW_CAPTURE_OPERATION make_operation(const std::string& _sId = "operation-1")
	{
		domain::S_NEW_CAPTURE_OPERATION Operation;
		Operation.sId          = _sId;
		Operation.sDocumentId  = "document-1";
		Operation.eSource      = domain::E_CAPTURE_OPERATION_SOURCE::Typing;
		Operation.eSplitPolicy = domain::E_SPLIT_POLICY::Keep;
		Operation.nCreatedAtUs = 2000;
		return(Operation);
	}

	// 원본 _card.
	domain::S_NEW_CARD make_card(int _nNumber, const std::string& _sBody)
	{
		domain::S_NEW_CARD Card;
		Card.sId             = "card-" + std::to_string(_nNumber);
		Card.sRevisionId     = "revision-" + std::to_string(_nNumber);
		Card.sEventId        = "event-" + std::to_string(_nNumber);
		Card.nPositionKey    = static_cast<std::int64_t>(_nNumber) * 1024;
		Card.sBody           = _sBody;
		Card.eCardSource     = domain::E_CARD_SOURCE::Typing;
		Card.eEventSource    = domain::E_EVENT_SOURCE::Typing;
		Card.eRevisionSource = domain::E_REVISION_SOURCE::Edit;
		Card.nCreatedAtUs    = 2000 + _nNumber;
		return(Card);
	}

	std::vector<domain::S_CARD> create_two_cards(C_FIXTURE& _Fixture)
	{
		std::vector<domain::S_CARD> Created;
		REQUIRE(_Fixture.Repo().CreateCards(
			make_operation(),
			{ make_card(1, u8s(u8"첫 카드")), make_card(2, u8s(u8"두 번째 카드")) },
			&Created) == storage::E_REPO_RESULT::Ok);
		REQUIRE(Created.size() == 2);
		return(Created);
	}

	using SqlValue = std::variant<std::string, std::int64_t>;

	// 직접 SQL 을 값 묶음과 함께 실행하고 SQLite 결과 코드를 돌려준다. 오류 문구는 _psError 에 담는다.
	int run_sql(sqlite3* _pConnection, const char* _pszSql, const std::vector<SqlValue>& _Values,
		std::string* _psError)
	{
		sqlite3_stmt* pStmt = nullptr;
		REQUIRE(::sqlite3_prepare_v2(_pConnection, _pszSql, -1, &pStmt, nullptr) == SQLITE_OK);
		for (std::size_t i = 0; i < _Values.size(); ++i)
		{
			const int nIndex = static_cast<int>(i + 1);
			if (const std::string* psText = std::get_if<std::string>(&_Values[i]))
			{
				REQUIRE(::sqlite3_bind_text(
					pStmt, nIndex, psText->c_str(), static_cast<int>(psText->size()), SQLITE_TRANSIENT)
					== SQLITE_OK);
			}
			else
			{
				REQUIRE(::sqlite3_bind_int64(pStmt, nIndex, std::get<std::int64_t>(_Values[i])) == SQLITE_OK);
			}
		}
		const int nStep = ::sqlite3_step(pStmt);
		*_psError = ::sqlite3_errmsg(_pConnection);
		::sqlite3_finalize(pStmt);
		return(nStep);
	}
}

// 대응 원본: tests/integration/test_repositories.py::test_split_input_preserves_original_text_once
TEST_CASE("PLAN-W1-0015 split input preserves original text once", "[store][storage][PLAN-W1-0015]")
{
	C_FIXTURE Fixture("p0015");
	create_document(Fixture);
	const std::string sOriginal = u8s(u8"첫 문단\n\n두 번째 문단");

	domain::S_NEW_CAPTURE_OPERATION Operation = make_operation("operation-split");
	Operation.eSource       = domain::E_CAPTURE_OPERATION_SOURCE::Paste;
	Operation.eSplitPolicy  = domain::E_SPLIT_POLICY::SplitByBlankLine;
	Operation.sOriginalText = sOriginal;

	std::vector<domain::S_CARD> Created;
	REQUIRE(Fixture.Repo().CreateCards(
		Operation,
		{ make_card(1, u8s(u8"첫 문단")), make_card(2, u8s(u8"두 번째 문단")) },
		&Created) == storage::E_REPO_RESULT::Ok);

	domain::S_CAPTURE_OPERATION Stored;
	REQUIRE(Fixture.Repo().GetCaptureOperation(Operation.sId, &Stored) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Stored.sOriginalText == std::optional<std::string>(sOriginal));
	REQUIRE(Stored.sOriginalHash == std::optional<std::string>(storage::TextHash(sOriginal)));
}

// 대응 원본: tests/integration/test_repositories.py::test_partial_unique_indexes_enforce_active_card_and_draft_rules
TEST_CASE("PLAN-W1-0016 partial unique indexes enforce active card and draft rules", "[store][storage][PLAN-W1-0016][WTL-CAP-PD-009][WTL-CAP-PD-010]")
{
	C_FIXTURE Fixture("p0016");
	create_document(Fixture);
	const std::vector<domain::S_CARD> Cards = create_two_cards(Fixture);
	const domain::S_CARD& First  = Cards[0];
	const domain::S_CARD& Second = Cards[1];

	REQUIRE(Fixture.Repo().UpdateCardPosition(
		Second.sId, First.nPositionKey, Second.sCurrentRevisionId.value_or(""))
		== storage::E_REPO_RESULT::Failed);
	REQUIRE(contains(Fixture.Db().LastError(), "constraint failed"));

	REQUIRE(Fixture.Repo().UpdateCardDeletedState(
		First.sId, First.nPositionKey, std::int64_t{ 3000 }, First.sCurrentRevisionId.value_or(""))
		== storage::E_REPO_RESULT::Ok);
	REQUIRE(Fixture.Repo().UpdateCardPosition(
		Second.sId, First.nPositionKey, Second.sCurrentRevisionId.value_or(""))
		== storage::E_REPO_RESULT::Ok);

	domain::S_DRAFT Draft;
	Draft.sId                  = "draft-1";
	Draft.sDocumentId          = "document-1";
	Draft.sCardId              = Second.sId;
	Draft.eDraftKind           = domain::E_DRAFT_KIND::Edit;
	Draft.sBaseRevisionId      = Second.sCurrentRevisionId;
	Draft.sDraftText           = u8s(u8"편집 중");
	Draft.sDraftHash           = storage::TextHash(u8s(u8"편집 중"));
	Draft.nCursorPositionQchar = 4;
	Draft.nUpdatedAtUs         = 4000;
	REQUIRE(Fixture.Repo().CreateDraft(Draft) == storage::E_REPO_RESULT::Ok);

	domain::S_DRAFT Duplicate = Draft;
	Duplicate.sId = "draft-2";
	REQUIRE(Fixture.Repo().CreateDraft(Duplicate) == storage::E_REPO_RESULT::Failed);
	REQUIRE(contains(Fixture.Db().LastError(), "constraint failed"));

	for (const char* pszId : { "draft-new-1", "draft-new-2" })
	{
		domain::S_DRAFT New = Draft;
		New.sId             = pszId;
		New.sCardId         = std::nullopt;
		New.eDraftKind      = domain::E_DRAFT_KIND::New;
		New.sBaseRevisionId = std::nullopt;
		INFO(pszId);
		REQUIRE(Fixture.Repo().CreateDraft(New) == storage::E_REPO_RESULT::Ok);
	}
}

// 대응 원본: tests/integration/test_repositories.py::test_new_input_split_requires_original_and_existing_transform_forbids_it
TEST_CASE("PLAN-W1-0017 new input split requires original and existing transform forbids it", "[store][storage][PLAN-W1-0017]")
{
	C_FIXTURE Fixture("p0017");
	create_document(Fixture);

	domain::S_NEW_CAPTURE_OPERATION Missing = make_operation("operation-missing-original");
	Missing.eSource      = domain::E_CAPTURE_OPERATION_SOURCE::Paste;
	Missing.eSplitPolicy = domain::E_SPLIT_POLICY::SplitByBlankLine;

	domain::S_NEW_CAPTURE_OPERATION Duplicated = make_operation("operation-existing-split");
	Duplicated.eSource       = domain::E_CAPTURE_OPERATION_SOURCE::Split;
	Duplicated.eSplitPolicy  = domain::E_SPLIT_POLICY::SplitByBlankLine;
	Duplicated.sOriginalText = u8s(u8"기존 카드 원문");

	std::vector<domain::S_CARD> Created;
	REQUIRE(Fixture.Repo().CreateCards(Missing, { make_card(1, u8s(u8"첫 문단")) }, &Created)
		== storage::E_REPO_RESULT::Invalid);
	REQUIRE(contains(Fixture.Db().LastError(), "정확한 원문"));
	REQUIRE(Fixture.Repo().CreateCards(Duplicated, { make_card(2, u8s(u8"둘째 문단")) }, &Created)
		== storage::E_REPO_RESULT::Invalid);
	REQUIRE(contains(Fixture.Db().LastError(), "중복 저장"));
}

// 대응 원본: tests/integration/test_repositories.py::test_database_rejects_cross_card_current_and_parent_revisions
TEST_CASE("PLAN-W1-0018 database rejects cross card current and parent revisions", "[store][storage][PLAN-W1-0018]")
{
	C_FIXTURE Fixture("p0018");
	create_document(Fixture);
	std::vector<domain::S_CARD> Created;
	REQUIRE(Fixture.Repo().CreateCards(
		make_operation(),
		{ make_card(1, u8s(u8"첫 카드")), make_card(2, u8s(u8"둘째 카드")) },
		&Created) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Created.size() == 2);
	const domain::S_CARD& First  = Created[0];
	const domain::S_CARD& Second = Created[1];

	std::string sError;
	const int nUpdate = run_sql(
		Fixture.Db().Handle(),
		"UPDATE cards SET body = ?, body_hash = ?, current_revision_id = ? WHERE id = ?",
		{ Second.sBody, Second.sBodyHash, Second.sCurrentRevisionId.value_or(""), First.sId },
		&sError);
	REQUIRE(nUpdate == SQLITE_CONSTRAINT);
	REQUIRE(contains(sError, u8s(u8"현재 리비전")));

	domain::S_EDIT_EVENT Event;
	Event.sEventId      = "cross-parent-event";
	Event.sDocumentId   = First.sDocumentId;
	Event.sCardId       = First.sId;
	Event.eEventType    = domain::E_EVENT_TYPE::Update;
	Event.eSource       = domain::E_EVENT_SOURCE::Edit;
	Event.nOccurredAtUs = 4000;
	Event.sDetailsJson  = "{}";
	domain::S_EDIT_EVENT Stored;
	REQUIRE(Fixture.Repo().CreateEvent(Event, &Stored) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Stored.nEventSeq.has_value());

	const std::string sBody = u8s(u8"교차 부모");
	const int nInsert = run_sql(
		Fixture.Db().Handle(),
		"INSERT INTO card_revisions("
		"    id, card_id, event_seq, parent_revision_id,"
		"    body, body_hash, source, created_at_us"
		") VALUES (?, ?, ?, ?, ?, ?, 'edit', ?)",
		{ std::string("cross-parent-revision"), First.sId, *Stored.nEventSeq,
		  Second.sCurrentRevisionId.value_or(""), sBody, storage::TextHash(sBody), std::int64_t{ 4000 } },
		&sError);
	REQUIRE(nInsert == SQLITE_CONSTRAINT);
	REQUIRE(contains(sError, u8s(u8"같은 카드")));
}

// 대응 원본: tests/integration/test_repositories.py::test_capture_counter_requires_transaction_and_cannot_go_back_or_delete
TEST_CASE("PLAN-W1-0019 capture counter requires transaction and cannot go back or delete", "[store][storage][PLAN-W1-0019][WTL-CAP-PD-013]")
{
	C_FIXTURE Fixture("p0019");
	// 원본은 발급 함수를 직접 부른다. 이식본은 그 함수가 private 이라 공개 seam 으로 관측한다.
	// 문서를 두는 것은 거절이 사라졌을 때 행이 실제로 쓰여 아래 개수 검사가 잡게 하려는 것이다.
	create_document(Fixture);
	std::vector<domain::S_CARD> Created;
	REQUIRE(Fixture.Repo().CreateCardsInActiveTransaction(
		make_operation(), { make_card(1, u8s(u8"첫 카드")) }, &Created)
		== storage::E_REPO_RESULT::Failed);
	REQUIRE(Fixture.Db().LastError() == "카드 생성 seam은 활성 트랜잭션이 필요합니다.");
	REQUIRE(Fixture.CaptureCounter() == 1);
	REQUIRE(Fixture.Count("capture_operations") == 0);
	REQUIRE(Fixture.Count("cards") == 0);
	REQUIRE(Fixture.Count("card_revisions") == 0);
	REQUIRE(Fixture.Count("edit_events") == 0);

	REQUIRE_FALSE(Fixture.Db().Execute("UPDATE counters SET next_value = 0 WHERE name = 'capture'"));
	REQUIRE(::sqlite3_errcode(Fixture.Db().Handle()) == SQLITE_CONSTRAINT);
	REQUIRE(contains(Fixture.Db().LastError(), u8s(u8"감소")));
	REQUIRE_FALSE(Fixture.Db().Execute("DELETE FROM counters WHERE name = 'capture'"));
	REQUIRE(::sqlite3_errcode(Fixture.Db().Handle()) == SQLITE_CONSTRAINT);
	REQUIRE(contains(Fixture.Db().LastError(), u8s(u8"삭제")));
	REQUIRE(Fixture.CaptureCounter() == 1);
}

// 대응 원본: tests/integration/test_repositories.py::test_document_crud
TEST_CASE("PLAN-W1-0020 document crud", "[store][storage][PLAN-W1-0020]")
{
	C_FIXTURE Fixture("p0020");
	const domain::S_DOCUMENT Document = create_document(Fixture);

	domain::S_DOCUMENT Updated;
	Updated.sId           = Document.sId;
	Updated.sTitle        = u8s(u8"바뀐 제목");
	Updated.nCreatedAtUs  = Document.nCreatedAtUs;
	Updated.nUpdatedAtUs  = 2000;
	Updated.nArchivedAtUs = 2000;

	REQUIRE(Fixture.Repo().UpdateDocument(Updated) == storage::E_REPO_RESULT::Ok);
	domain::S_DOCUMENT Stored;
	REQUIRE(Fixture.Repo().GetDocument(Document.sId, &Stored) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Stored == Updated);
	std::vector<domain::S_DOCUMENT> Listed;
	REQUIRE(Fixture.Repo().ListDocuments(&Listed) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Listed == std::vector<domain::S_DOCUMENT>{ Updated });
	REQUIRE(Fixture.Repo().DeleteDocument(Document.sId) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Fixture.Repo().GetDocument(Document.sId, &Stored) == storage::E_REPO_RESULT::NotFound);
}

// 대응 원본: tests/integration/test_file_binding_repository.py::test_capture_source_enum_is_untouched_by_the_binding_feature
TEST_CASE("PLAN-W1-9001 capture source enum is untouched by the binding feature", "[store][storage][PLAN-W1-9001]")
{
	// 열거형 값을 0 부터 훑어 저장 철자 전체를 모은다. 표에 없는 값의 ToText 는 빈 문자열이다.
	std::set<std::string> Values;
	for (int i = 0; i < 64; ++i)
	{
		const std::string_view sText = domain::ToText(static_cast<domain::E_CAPTURE_OPERATION_SOURCE>(i));
		if (!sText.empty()) { Values.emplace(sText); }
	}

	REQUIRE(Values == std::set<std::string>{ "typing", "paste", "import", "mixed", "split", "merge", "system" });
}
