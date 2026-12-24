#include "backup_test_support.h"

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/document_service.h"
#include "pynote/core/domain/paragraph_parser.h"

#include <process.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 파이썬 원본 ui/panels/document_navigator.py 가 UI 계층에서 하던 상태 전이와 목록 질의다.
// 원본 시험은 창을 거치므로 그 대응은 harness/src/w7_document_navigator_test.cpp 가 지고,
// 여기서는 원본 소스의 분기를 서비스 경계에서 잠근다.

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
			m_Service = std::make_unique<application::C_DOCUMENT_SERVICE>(m_Database, m_Repositories,
				[this]() { ++m_nClockCalls; return(m_nNow); },
				[this]() { return("generated-" + std::to_string(++m_nId)); });
			m_Cards = std::make_unique<application::C_CARD_SERVICE>(m_Database, m_Repositories, m_Parser,
				[this]() { return(++m_nCardClock); },
				[this]() { return("card-data-" + std::to_string(++m_nId)); });
		}

		void Seed(const std::string& _sId, const std::string& _sTitle, std::int64_t _nCreatedAtUs,
			std::int64_t _nUpdatedAtUs, std::optional<std::int64_t> _nArchivedAtUs = std::nullopt,
			std::optional<std::int64_t> _nTrashedAtUs = std::nullopt)
		{
			domain::S_DOCUMENT Document;
			Document.sId           = _sId;
			Document.sTitle        = _sTitle;
			Document.nCreatedAtUs  = _nCreatedAtUs;
			Document.nUpdatedAtUs  = _nUpdatedAtUs;
			Document.nArchivedAtUs = _nArchivedAtUs;
			Document.nTrashedAtUs  = _nTrashedAtUs;
			REQUIRE(m_Repositories.CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
		}

		domain::S_DOCUMENT Load(const std::string& _sId)
		{
			domain::S_DOCUMENT Document;
			REQUIRE(m_Repositories.GetDocument(_sId, &Document) == storage::E_REPO_RESULT::Ok);
			return(Document);
		}

		domain::S_CARD AddCard(const std::string& _sDocumentId, const std::string& _sBody)
		{
			domain::S_CARD Card;
			REQUIRE(m_Cards->CreateCard(_sDocumentId, _sBody, domain::E_CAPTURE_OPERATION_SOURCE::Typing,
				std::nullopt, &Card) == application::E_CARD_SERVICE_RESULT::Ok);
			return(Card);
		}

		void DeleteCard(const domain::S_CARD& _Card)
		{
			domain::S_CARD Deleted;
			REQUIRE(m_Cards->SoftDelete(_Card.sId, _Card.sCurrentRevisionId, false, std::nullopt, &Deleted) ==
				application::E_CARD_SERVICE_RESULT::Ok);
		}

		std::vector<std::string> Ids(application::E_DOCUMENT_VIEW _eView, const std::string& _sQuery)
		{
			std::vector<application::S_DOCUMENT_SUMMARY> Summaries;
			REQUIRE(m_Service->ListSummaries(_eView, _sQuery, &Summaries) == application::E_DOCUMENT_RESULT::Ok);
			std::vector<std::string> Result;
			for (const auto& Summary : Summaries) { Result.push_back(Summary.Document.sId); }
			return(Result);
		}

		application::C_DOCUMENT_SERVICE& Service() { return(*m_Service); }
		storage::C_DATABASE& Db() { return(m_Database); }

		std::int64_t m_nNow{ 5000 };
		int          m_nClockCalls{ 0 };

	private:
		C_TEMP_TREE                                      m_Tree;
		std::string                                      m_sPath;
		storage::C_DATABASE                              m_Database;
		storage::C_REPOSITORIES                          m_Repositories;
		domain::C_PARAGRAPH_PARSER                       m_Parser;
		std::unique_ptr<application::C_DOCUMENT_SERVICE> m_Service;
		std::unique_ptr<application::C_CARD_SERVICE>     m_Cards;
		std::int64_t                                     m_nCardClock{ 100 };
		int                                              m_nId{ 0 };
	};

	using V = application::E_DOCUMENT_VIEW;
	using R = application::E_DOCUMENT_RESULT;
}

// 대응 원본: 없음. 원본 _rename_from_dialog 의 분기를 서비스 경계에서 본다. pytest node ID 는 존재하지 않는다.
TEST_CASE("문서 이름 변경은 파이썬 공백을 걷고 빈 제목과 없는 문서를 저장 전에 거절한다", "[store][document-navigator]")
{
	C_FIXTURE Fixture("navi_rename");
	Fixture.Seed("d1", u8s(u8"자료 조사"), 10, 20, 30);

	domain::S_DOCUMENT Out;
	Out.sId = "untouched";
	// 파이썬 str.strip 은 전각 공백(U+3000)과 줄바꿈 없는 공백(U+00A0)도 걷는다.
	REQUIRE(Fixture.Service().RenameDocument("d1", u8s(u8"\u00a0 \u3000\t"), &Out) == R::Invalid);
	REQUIRE(Fixture.Db().LastError() == u8s(u8"문서 제목은 비어 있을 수 없습니다."));
	// 원본은 제목 검사가 문서 조회보다 앞이다.
	REQUIRE(Fixture.Service().RenameDocument("missing", "   ", &Out) == R::Invalid);
	REQUIRE(Fixture.Service().RenameDocument("missing", "x", &Out) == R::NotFound);
	REQUIRE(Fixture.Db().LastError() == u8s(u8"존재하지 않는 문서입니다: ") + "missing");
	REQUIRE(Out.sId == "untouched");
	REQUIRE(Fixture.m_nClockCalls == 0);
	REQUIRE(Fixture.Load("d1").sTitle == u8s(u8"자료 조사"));

	REQUIRE(Fixture.Service().RenameDocument("d1", u8s(u8"\u3000 조사 자료 \r\n"), &Out) == R::Ok);
	REQUIRE(Fixture.m_nClockCalls == 1);
	REQUIRE(Out == Fixture.Load("d1"));
	REQUIRE(Out.sTitle == u8s(u8"조사 자료"));
	REQUIRE(Out.nUpdatedAtUs == 5000);
	REQUIRE(Out.nCreatedAtUs == 10);
	REQUIRE(Out.nArchivedAtUs == std::optional<std::int64_t>{ 30 });
}

// 대응 원본: 없음. 원본의 상태 전이를 서비스 경계에서 본다. pytest node ID 는 존재하지 않는다.
TEST_CASE("보관과 휴지통 이동은 한 시각을 두 필드에 쓰고 복구와 보관 해제는 제 필드만 비운다", "[store][document-navigator][WTL-CAP-FI-049][WTL-CAP-FI-050]")
{
	C_FIXTURE Fixture("navi_state");
	Fixture.Seed("d1", "doc", 10, 20);

	domain::S_DOCUMENT Out;
	Fixture.m_nNow = 100;
	REQUIRE(Fixture.Service().ArchiveDocument("d1", &Out) == R::Ok);
	REQUIRE(Fixture.m_nClockCalls == 1);
	REQUIRE(Fixture.Load("d1").nArchivedAtUs == std::optional<std::int64_t>{ 100 });
	REQUIRE(Fixture.Load("d1").nUpdatedAtUs == 100);

	Fixture.m_nNow = 200;
	REQUIRE(Fixture.Service().TrashDocument("d1", &Out) == R::Ok);
	REQUIRE(Fixture.Load("d1").nTrashedAtUs == std::optional<std::int64_t>{ 200 });
	REQUIRE(Fixture.Load("d1").nArchivedAtUs == std::optional<std::int64_t>{ 100 });
	REQUIRE(Fixture.Load("d1").nUpdatedAtUs == 200);

	// 복구는 이전 보관 상태로 돌아간다.
	Fixture.m_nNow = 300;
	REQUIRE(Fixture.Service().RestoreDocument("d1", &Out) == R::Ok);
	REQUIRE_FALSE(Fixture.Load("d1").nTrashedAtUs.has_value());
	REQUIRE(Fixture.Load("d1").nArchivedAtUs == std::optional<std::int64_t>{ 100 });
	REQUIRE(Fixture.Load("d1").nUpdatedAtUs == 300);

	Fixture.m_nNow = 400;
	REQUIRE(Fixture.Service().UnarchiveDocument("d1", &Out) == R::Ok);
	REQUIRE_FALSE(Fixture.Load("d1").nArchivedAtUs.has_value());
	REQUIRE(Fixture.Load("d1").nUpdatedAtUs == 400);
	REQUIRE(Out == Fixture.Load("d1"));

	Out.sId = "untouched";
	REQUIRE(Fixture.Service().ArchiveDocument("missing", &Out) == R::NotFound);
	REQUIRE(Fixture.Service().TrashDocument("missing", &Out) == R::NotFound);
	REQUIRE(Fixture.Service().RestoreDocument("missing", &Out) == R::NotFound);
	REQUIRE(Fixture.Service().UnarchiveDocument("missing", &Out) == R::NotFound);
	REQUIRE(Out.sId == "untouched");
	REQUIRE(Fixture.m_nClockCalls == 4);
}

// 대응 원본: 없음. 원본의 목록 질의를 서비스 경계에서 본다. pytest node ID 는 존재하지 않는다.
TEST_CASE("문서 요약은 보기별로 거르고 갱신 생성 ID 순으로 정렬하며 삭제 카드를 빼고 코드포인트를 센다", "[store][document-navigator]")
{
	C_FIXTURE Fixture("navi_list");
	Fixture.Seed("b", u8s(u8"같은 시각 b"), 5, 50);
	Fixture.Seed("a", u8s(u8"같은 시각 a"), 5, 50);
	Fixture.Seed("newer-created", "created later", 6, 50);
	Fixture.Seed("latest", "latest", 1, 60);
	Fixture.Seed("archived", "archived", 1, 70, 7);
	Fixture.Seed("trashed", "trashed", 1, 80, std::nullopt, 8);
	Fixture.Seed("both", "both", 1, 90, 7, 8);

	REQUIRE(Fixture.Ids(V::Active, "") == std::vector<std::string>{ "latest", "newer-created", "a", "b" });
	REQUIRE(Fixture.Ids(V::Archived, "") == std::vector<std::string>{ "archived" });
	REQUIRE(Fixture.Ids(V::Trashed, "") == std::vector<std::string>{ "both", "trashed" });

	const domain::S_CARD First = Fixture.AddCard("latest", u8s(u8"한글과 emoji \U0001F9ED"));
	const domain::S_CARD Second = Fixture.AddCard("latest", "gone");
	Fixture.DeleteCard(Second);
	std::vector<application::S_DOCUMENT_SUMMARY> Summaries;
	REQUIRE(Fixture.Service().ListSummaries(V::Active, "latest", &Summaries) == R::Ok);
	REQUIRE(Summaries.size() == 1);
	REQUIRE(Summaries[0].nCardCount == 1);
	REQUIRE(Summaries[0].nCharacterCount == 11);
}

// 대응 원본: 없음. 원본의 제목 거르기를 서비스 경계에서 본다. pytest node ID 는 존재하지 않는다.
TEST_CASE("문서 제목 검색은 앞뒤 공백을 걷은 casefold 부분 일치이고 카드 본문은 보지 않는다", "[store][document-navigator][WTL-CAP-FI-040]")
{
	C_FIXTURE Fixture("navi_query");
	Fixture.Seed("street", u8s(u8"Stra\u00dfe 안내"), 1, 10);
	Fixture.Seed("other", "Other", 2, 20);
	Fixture.Seed("gone", "Strasse old", 3, 30, std::nullopt, 9);
	Fixture.AddCard("other", "strasse in body only");

	// casefold 는 소문자화가 아니라 접기라 U+00DF 가 ss 와 만난다.
	REQUIRE(Fixture.Ids(V::Active, u8s(u8"\u3000 STRASSE \t")) == std::vector<std::string>{ "street" });
	REQUIRE(Fixture.Ids(V::Trashed, "strasse") == std::vector<std::string>{ "gone" });
	REQUIRE(Fixture.Ids(V::Active, u8s(u8"안내")) == std::vector<std::string>{ "street" });
	REQUIRE(Fixture.Ids(V::Active, "nothing").empty());
	// 공백뿐인 검색어는 검색어가 없는 것과 같다.
	REQUIRE(Fixture.Ids(V::Active, "   ").size() == 2);
}
