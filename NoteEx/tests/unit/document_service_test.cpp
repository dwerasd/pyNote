#include "backup_test_support.h"

#include "pynote/core/application/document_service.h"

#include <process.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 파이썬 원본 src/pynote/application/document_service.py 의 기본 제목·생성 계약이다.
// 파이썬 시험 트리에는 이 모듈을 직접 단정하는 시험이 없어, 주석의 node ID 는 이 함수를
// 부르는 UI 시험이다. 판정 기준은 원본 소스다.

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

		std::size_t DocumentCount()
		{
			std::vector<domain::S_DOCUMENT> Documents;
			REQUIRE(m_Repositories.ListDocuments(&Documents) == storage::E_REPO_RESULT::Ok);
			return(Documents.size());
		}

		void SeedDocument(
			const std::string& _sId,
			const std::string& _sTitle,
			std::optional<std::int64_t> _nArchivedAtUs = std::nullopt,
			std::optional<std::int64_t> _nTrashedAtUs = std::nullopt)
		{
			domain::S_DOCUMENT Document;
			Document.sId           = _sId;
			Document.sTitle        = _sTitle;
			Document.nCreatedAtUs  = 1;
			Document.nUpdatedAtUs  = 1;
			Document.nArchivedAtUs = _nArchivedAtUs;
			Document.nTrashedAtUs  = _nTrashedAtUs;
			REQUIRE(m_Repositories.CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
		}

	private:
		C_TEMP_TREE             m_Tree;
		std::string             m_sPath;
		storage::C_DATABASE     m_Database;
		storage::C_REPOSITORIES m_Repositories;
	};

	// 시계·식별자 호출을 순서대로 적는 서비스 한 벌이다.
	struct S_RECORDER
	{
		std::vector<std::string> Calls;
		int                      nNextId{ 0 };
	};

	application::C_DOCUMENT_SERVICE make_service(C_FIXTURE& _Fixture, S_RECORDER& _Recorder)
	{
		return(application::C_DOCUMENT_SERVICE(
			_Fixture.Db(), _Fixture.Repo(),
			[&_Recorder]()
			{
				_Recorder.Calls.push_back("clock");
				return(std::int64_t{ 5000 });
			},
			[&_Recorder]()
			{
				_Recorder.Calls.push_back("id");
				return("document-" + std::to_string(++_Recorder.nNextId));
			}));
	}

	std::string create_title(application::C_DOCUMENT_SERVICE& _Service, const std::optional<std::string>& _sTitle)
	{
		domain::S_DOCUMENT Document;
		REQUIRE(_Service.CreateDocument(_sTitle, &Document) == application::E_DOCUMENT_RESULT::Ok);
		return(Document.sTitle);
	}

	std::string next_title(application::C_DOCUMENT_SERVICE& _Service)
	{
		std::string sTitle;
		REQUIRE(_Service.NextDefaultTitle(&sTitle) == application::E_DOCUMENT_RESULT::Ok);
		return(sTitle);
	}
}

// 대응 원본: tests/ui/test_document_navigator.py::test_trashed_document_is_hidden_and_can_be_restored
TEST_CASE("document default title takes the first free name including gaps", "[store][storage][WTL-CAP-FI-045]")
{
	{
		C_FIXTURE Fixture("d9501a");
		S_RECORDER Recorder;
		application::C_DOCUMENT_SERVICE Service = make_service(Fixture, Recorder);

		REQUIRE(next_title(Service) == u8s(u8"새 문서"));
		REQUIRE(create_title(Service, std::nullopt) == u8s(u8"새 문서"));
		REQUIRE(create_title(Service, std::nullopt) == u8s(u8"새 문서 2"));
		REQUIRE(create_title(Service, u8s(u8"새 문서 4")) == u8s(u8"새 문서 4"));
		REQUIRE(next_title(Service) == u8s(u8"새 문서 3"));
		REQUIRE(create_title(Service, std::nullopt) == u8s(u8"새 문서 3"));
		REQUIRE(next_title(Service) == u8s(u8"새 문서 5"));
	}
	{
		// 번호 붙은 이름만 있으면 번호 없는 이름이 먼저다.
		C_FIXTURE Fixture("d9501b");
		Fixture.SeedDocument("seed-2", u8s(u8"새 문서 2"));
		S_RECORDER Recorder;
		application::C_DOCUMENT_SERVICE Service = make_service(Fixture, Recorder);
		REQUIRE(next_title(Service) == u8s(u8"새 문서"));
	}
}

// 대응 원본: tests/ui/test_document_navigator.py::test_archive_rename_title_filter_and_metadata
TEST_CASE("document default title counts archived and trashed documents", "[store][storage]")
{
	C_FIXTURE Fixture("d9502");
	Fixture.SeedDocument("archived", u8s(u8"새 문서"), std::int64_t{ 10 }, std::nullopt);
	Fixture.SeedDocument("trashed", u8s(u8"새 문서 2"), std::nullopt, std::int64_t{ 10 });
	S_RECORDER Recorder;
	application::C_DOCUMENT_SERVICE Service = make_service(Fixture, Recorder);

	REQUIRE(next_title(Service) == u8s(u8"새 문서 3"));
	REQUIRE(create_title(Service, std::nullopt) == u8s(u8"새 문서 3"));
}

// 대응 원본: tests/ui/test_document_navigator.py::test_archive_rename_title_filter_and_metadata
TEST_CASE("create document strips unicode whitespace like python", "[store][storage]")
{
	C_FIXTURE Fixture("d9503");
	S_RECORDER Recorder;
	application::C_DOCUMENT_SERVICE Service = make_service(Fixture, Recorder);

	// 앞뒤 공백(U+3000, U+00A0, U+2028, U+0085, U+001C 등)은 떼고, 안쪽 공백과 공백이 아닌
	// U+200B 는 남긴다.
	const std::string sTitle = u8s(
		u8"\u3000\u00a0 \t\r\n\u2028\u0085" u8"\x1c" u8"회의\u3000록 \u200b\u2029 \u3000");
	REQUIRE(create_title(Service, sTitle) == u8s(u8"회의\u3000록 \u200b"));
}

// 대응 원본: tests/ui/test_document_navigator.py::test_archive_rename_title_filter_and_metadata
TEST_CASE("create document rejects an empty title with a reason", "[store][storage]")
{
	C_FIXTURE Fixture("d9504");
	S_RECORDER Recorder;
	application::C_DOCUMENT_SERVICE Service = make_service(Fixture, Recorder);

	for (const std::string& sTitle : { std::string(), std::string("   "), u8s(u8"\u3000\u00a0") })
	{
		domain::S_DOCUMENT Document;
		Document.sId = "untouched";
		REQUIRE(Service.CreateDocument(sTitle, &Document) == application::E_DOCUMENT_RESULT::Invalid);
		REQUIRE(Fixture.Db().LastError() == "문서 제목은 비어 있을 수 없습니다.");
		REQUIRE(Document.sId == "untouched");
	}
	REQUIRE(Recorder.Calls.empty());
	REQUIRE(Fixture.DocumentCount() == 0);
}

// 대응 원본: tests/ui/test_document_navigator.py::test_trashed_document_is_hidden_and_can_be_restored
TEST_CASE("create document calls the clock before the id factory", "[store][storage]")
{
	C_FIXTURE Fixture("d9505");
	S_RECORDER Recorder;
	application::C_DOCUMENT_SERVICE Service = make_service(Fixture, Recorder);

	domain::S_DOCUMENT Document;
	REQUIRE(Service.CreateDocument(std::nullopt, &Document) == application::E_DOCUMENT_RESULT::Ok);

	REQUIRE(Recorder.Calls == std::vector<std::string>{ "clock", "id" });
	REQUIRE(Document.sId == "document-1");
	REQUIRE(Document.nCreatedAtUs == 5000);
	REQUIRE(Document.nUpdatedAtUs == 5000);
	REQUIRE_FALSE(Document.nArchivedAtUs.has_value());
	REQUIRE_FALSE(Document.nTrashedAtUs.has_value());
	domain::S_DOCUMENT Stored;
	REQUIRE(Fixture.Repo().GetDocument(Document.sId, &Stored) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Stored == Document);
}

// 대응 원본: tests/ui/test_document_navigator.py::test_trashed_document_is_hidden_and_can_be_restored
TEST_CASE("create document joins an already open transaction", "[store][storage]")
{
	C_FIXTURE Fixture("d9506");
	S_RECORDER Recorder;
	application::C_DOCUMENT_SERVICE Service = make_service(Fixture, Recorder);

	{
		storage::C_TRANSACTION Outer(Fixture.Db());
		REQUIRE(Outer.IsActive());
		domain::S_DOCUMENT Document;
		REQUIRE(Service.CreateDocument(std::nullopt, &Document) == application::E_DOCUMENT_RESULT::Ok);
		REQUIRE(::sqlite3_get_autocommit(Fixture.Db().Handle()) == 0);
		// 커밋하지 않고 벗어나면 바깥 트랜잭션과 함께 되돌아간다.
	}
	REQUIRE(Fixture.DocumentCount() == 0);

	storage::C_TRANSACTION Outer(Fixture.Db());
	REQUIRE(Outer.IsActive());
	domain::S_DOCUMENT Document;
	REQUIRE(Service.CreateDocument(std::nullopt, &Document) == application::E_DOCUMENT_RESULT::Ok);
	REQUIRE(Outer.Commit());
	REQUIRE(Fixture.DocumentCount() == 1);
}
