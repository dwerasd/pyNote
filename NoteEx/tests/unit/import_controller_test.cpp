#include "backup_test_support.h"

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/import_controller.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/platform/win32_import_support.h"

#include <process.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 파이썬 원본 tests/integration/test_import.py 의 컨트롤러 시험 이식이다. 원본의
// _ManualThreadPool 은 작업 대기열을 시험이 하나씩 돌리는 TaskRunner 이고, Qt 직결 신호는
// 게시 즉시 실행하는 OwnerPoster 다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain      = pynote::core::domain;
	namespace platform    = pynote::platform;
	namespace storage     = pynote::core::storage;

	using backup_support::C_TEMP_TREE;
	using backup_support::u8s;

	// integer 행(원본 document_id=7)은 타입 계약이 대신한다 - 문자열이 아닌 ID 는 넘길 수 없다.
	static_assert(!std::is_invocable_v<decltype(&application::C_IMPORT_CONTROLLER::StartImport),
		application::C_IMPORT_CONTROLLER&, const std::string&, int, const std::string&>);

	struct S_OBSERVED_READ
	{
		std::size_t nRequested{};
		std::size_t nReturned{};
	};

	struct S_COUNTS
	{
		std::int64_t nCards{};
		std::int64_t nRevisions{};
		std::int64_t nOperations{};
		std::int64_t nEvents{};
		bool operator==(const S_COUNTS&) const = default;
	};

	class C_FIXTURE
	{
	public:
		explicit C_FIXTURE(const std::string& _sName)
			: m_Tree(_sName + "_" + std::to_string(::_getpid())),
			  m_sPath(m_Tree.Child("pynote-test.sqlite3")),
			  m_Repositories(m_Database),
			  m_Pipeline(m_Parser, [](std::span<const std::uint8_t> _Bytes)
				  { return platform::DecodeWindowsCodePage(_Bytes, 949); }),
			  m_Service(m_Database, m_Repositories, m_Parser, []() { return(std::int64_t{ 10 }); },
				  [this]() { return("id-" + std::to_string(m_nId++)); })
		{
			REQUIRE(m_Database.Open(m_sPath));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, m_sPath);
			REQUIRE(Runner.Run(m_Database) == storage::E_MIGRATE_RESULT::Ok);
		}

		void Document(const std::string& _sId = "document-1")
		{
			domain::S_DOCUMENT Document;
			Document.sId = _sId;
			Document.sTitle = u8s(u8"가져오기");
			Document.nCreatedAtUs = 1;
			Document.nUpdatedAtUs = 1;
			REQUIRE(m_Repositories.CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
		}

		std::string Write(const std::string& _sName, const std::string& _sBytes)
		{
			const std::string sPath = this->Child(_sName);
			std::ofstream Output(std::filesystem::path(std::u8string(sPath.begin(), sPath.end())),
				std::ios::binary | std::ios::trunc);
			Output.write(_sBytes.data(), static_cast<std::streamsize>(_sBytes.size()));
			REQUIRE(Output.good());
			return(sPath);
		}

		// 컨트롤러가 받는 경로는 UTF-8 이다. 이름은 u8 이고 임시 폴더 경로는 ASCII 다.
		std::string Child(const std::string& _sName) const
		{
			const std::u8string sPath = (std::filesystem::path(m_Tree.Utf8())
				/ std::u8string(_sName.begin(), _sName.end())).u8string();
			return(std::string(sPath.begin(), sPath.end()));
		}

		std::int64_t Count(const char* _pszTable)
		{
			sqlite3_stmt* pStatement = nullptr;
			const std::string sSql = std::string("SELECT COUNT(*) FROM ") + _pszTable;
			REQUIRE(::sqlite3_prepare_v2(m_Database.Handle(), sSql.c_str(), -1, &pStatement, nullptr) == SQLITE_OK);
			REQUIRE(::sqlite3_step(pStatement) == SQLITE_ROW);
			const std::int64_t nValue = ::sqlite3_column_int64(pStatement, 0);
			::sqlite3_finalize(pStatement);
			return(nValue);
		}

		S_COUNTS Counts()
		{
			return{ this->Count("cards"), this->Count("card_revisions"),
				this->Count("capture_operations"), this->Count("edit_events") };
		}

		std::vector<domain::S_EDIT_EVENT> Events(const std::string& _sDocumentId = "document-1")
		{
			std::vector<domain::S_EDIT_EVENT> Result;
			REQUIRE(m_Repositories.ListEvents(_sDocumentId, &Result) == storage::E_REPO_RESULT::Ok);
			return(Result);
		}

		std::vector<std::string> Bodies(const std::string& _sDocumentId)
		{
			std::vector<domain::S_CARD> Cards;
			REQUIRE(m_Repositories.ListCards(_sDocumentId, &Cards) == storage::E_REPO_RESULT::Ok);
			std::vector<std::string> Result;
			for (const auto& Card : Cards) { Result.push_back(Card.sBody); }
			return(Result);
		}

		application::S_IMPORT_CONTROLLER_PORTS Ports()
		{
			application::S_IMPORT_CONTROLLER_PORTS Ports;
			Ports.Reader = [this](const std::string& _sPath, std::size_t _nMaximum,
				std::vector<std::uint8_t>* _pOut, std::string* _psError)
			{
				const bool bResult = platform::ReadFileBounded(_sPath, _nMaximum, _pOut, _psError);
				Reads.push_back({ _nMaximum, _pOut->size() });
				return(bResult);
			};
			Ports.Creator = application::MakeImportCardsCreator(m_Service, m_Database, m_Parser);
			Ports.CompletionRouter = [this](const std::string& _sWindow, const std::vector<domain::S_CARD>& _Cards)
			{
				Completions.push_back({ _sWindow, _Cards });
				Order.push_back("completion-router");
				if (OnCompletion) { OnCompletion(_sWindow, _Cards); }
			};
			Ports.FailureRouter = [this](const std::string& _sWindow, const std::string& _sMessage)
			{
				Failures.push_back({ _sWindow, _sMessage });
				Order.push_back("failure-router");
			};
			Ports.TaskRunner = [this](application::ImportTask _Task) { Pool.push_back(std::move(_Task)); };
			Ports.OwnerPoster = [](application::ImportTask _Task) { _Task(); };
			Ports.Log = [this](application::E_IMPORT_LOG_LEVEL _eLevel, const std::string& _sMessage)
			{
				Logs.push_back({ _eLevel, _sMessage });
			};
			return(Ports);
		}

		std::unique_ptr<application::C_IMPORT_CONTROLLER> Controller(application::S_IMPORT_CONTROLLER_PORTS _Ports)
		{
			auto pController = std::make_unique<application::C_IMPORT_CONTROLLER>(m_Pipeline, std::move(_Ports));
			pController->SetImportedSink([this](const std::vector<domain::S_CARD>& _Cards)
			{
				Imported.push_back(_Cards);
				Order.push_back("imported");
			});
			pController->SetFailedSink([this](const std::string& _sMessage)
			{
				Failed.push_back(_sMessage);
				Order.push_back("failed");
			});
			return(pController);
		}

		std::unique_ptr<application::C_IMPORT_CONTROLLER> Controller() { return(this->Controller(this->Ports())); }

		// 원본 thread_pool.complete().
		void Complete()
		{
			REQUIRE_FALSE(Pool.empty());
			application::ImportTask Task = std::move(Pool.front());
			Pool.pop_front();
			Task();
		}

		std::vector<std::string> Warnings() const
		{
			std::vector<std::string> Result;
			for (const auto& Log : Logs)
			{
				if (Log.first == application::E_IMPORT_LOG_LEVEL::Warning) { Result.push_back(Log.second); }
			}
			return(Result);
		}

		storage::C_DATABASE& Db() { return(m_Database); }
		storage::C_REPOSITORIES& Repo() { return(m_Repositories); }
		domain::C_PARAGRAPH_PARSER& Parser() { return(m_Parser); }
		application::C_CARD_SERVICE& Service() { return(m_Service); }

		std::deque<application::ImportTask> Pool;
		std::vector<S_OBSERVED_READ> Reads;
		std::vector<std::pair<std::string, std::vector<domain::S_CARD>>> Completions;
		std::vector<std::pair<std::string, std::string>> Failures;
		std::vector<std::vector<domain::S_CARD>> Imported;
		std::vector<std::string> Failed;
		std::vector<std::pair<application::E_IMPORT_LOG_LEVEL, std::string>> Logs;
		std::vector<std::string> Order;
		std::function<void(const std::string&, const std::vector<domain::S_CARD>&)> OnCompletion;

	private:
		C_TEMP_TREE m_Tree;
		std::string m_sPath;
		storage::C_DATABASE m_Database;
		storage::C_REPOSITORIES m_Repositories;
		domain::C_PARAGRAPH_PARSER m_Parser;
		application::C_IMPORT_PIPELINE m_Pipeline;
		application::C_CARD_SERVICE m_Service;
		int m_nId{ 0 };
	};

	using S_ROUTE = std::pair<std::string, std::string>;

	const std::string NO_DOCUMENT_MESSAGE = u8s(u8"가져올 활성 문서가 없습니다.");
	const std::string BLANK_MESSAGE = u8s(u8"가져올 비어 있지 않은 문단이 없습니다.");
	const std::string OS_ERROR_MESSAGE = u8s(u8"파일을 가져올 수 없습니다. 파일을 읽을 수 있는지, 가져올 내용이 비어 있지 않은지 확인하세요.");

	void check_invalid_document(const std::string& _sName, const std::optional<std::string>& _sDocumentId)
	{
		C_FIXTURE Fixture(_sName);
		Fixture.Document();
		const std::string sPath = Fixture.Write("invalid-document-id.txt", u8s(u8"시작되면 안 되는 가져오기"));
		const auto pController = Fixture.Controller();
		const S_COUNTS Before = Fixture.Counts();

		pController->StartImport("invalid-id-window", _sDocumentId, sPath);

		REQUIRE(Fixture.Pool.empty());
		REQUIRE(pController->PendingCount() == 0);
		REQUIRE(Fixture.Failed == std::vector<std::string>{ NO_DOCUMENT_MESSAGE });
		REQUIRE(Fixture.Failures == std::vector<S_ROUTE>{ { "invalid-id-window", NO_DOCUMENT_MESSAGE } });
		REQUIRE(Fixture.Order == std::vector<std::string>{ "failed", "failure-router" });
		REQUIRE(Fixture.Imported.empty());
		REQUIRE(Fixture.Completions.empty());
		REQUIRE(Fixture.Counts() == Before);
		REQUIRE(Fixture.Bodies("document-1").empty());
	}
}

TEST_CASE("PLAN-W7-0008 import controller rejects extended whitespace without side effects", "[application][import][PLAN-W7-0008]")
{
	C_FIXTURE Fixture("w70008");
	Fixture.Document();
	const std::string sPath = Fixture.Write("extended-whitespace.txt", "\v\f");
	const auto pController = Fixture.Controller();
	const S_COUNTS Before = Fixture.Counts();
	const auto BeforeEvents = Fixture.Events();

	pController->StartImport("import-window", std::string("document-1"), sPath);
	Fixture.Complete();

	REQUIRE(Fixture.Failed == std::vector<std::string>{ BLANK_MESSAGE });
	REQUIRE(Fixture.Failures == std::vector<S_ROUTE>{ { "import-window", BLANK_MESSAGE } });
	REQUIRE(Fixture.Imported.empty());
	REQUIRE(Fixture.Completions.empty());
	REQUIRE(Fixture.Counts() == Before);
	REQUIRE(Fixture.Events() == BeforeEvents);
	REQUIRE(pController->PendingCount() == 0);
}

TEST_CASE("PLAN-W7-0009 async import stays with document selected at start", "[application][import][PLAN-W7-0009][WTL-CAP-PL-014]")
{
	C_FIXTURE Fixture("w70009");
	Fixture.Document("document-original");
	Fixture.Document("document-switched");
	const std::string sOriginal = Fixture.Write("original.txt", u8s(u8"원래 문서의 카드"));
	const std::string sSwitched = Fixture.Write("switched.txt", u8s(u8"전환된 문서의 카드"));
	const auto pController = Fixture.Controller();

	pController->StartImport("import-window", std::string("document-original"), sOriginal);
	pController->StartImport("import-window", std::string("document-switched"), sSwitched);
	REQUIRE(Fixture.Pool.size() == 2);
	REQUIRE(pController->PendingCount() == 2);
	// 먼저 시작한 A 요청의 작업만 끝낸다.
	Fixture.Complete();

	REQUIRE(Fixture.Pool.size() == 1);
	REQUIRE(pController->PendingCount() == 1);
	REQUIRE(Fixture.Bodies("document-original") == std::vector<std::string>{ u8s(u8"원래 문서의 카드") });
	REQUIRE(Fixture.Bodies("document-switched").empty());
	REQUIRE(Fixture.Completions.size() == 1);
	REQUIRE(Fixture.Completions[0].first == "import-window");
	std::vector<domain::S_CARD> Cards;
	REQUIRE(Fixture.Repo().ListCards("document-original", &Cards) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Fixture.Completions[0].second == Cards);
	REQUIRE(Fixture.Imported == std::vector<std::vector<domain::S_CARD>>{ Cards });
	REQUIRE(Cards[0].eSource == domain::E_CARD_SOURCE::Import);
	REQUIRE(Fixture.Failures.empty());
}

TEST_CASE("PLAN-W7-0010 import controller rejects empty document id synchronously without worker", "[application][import][PLAN-W7-0010]")
{
	check_invalid_document("w70010", std::string());
}

TEST_CASE("PLAN-W7-0011 import controller rejects missing document id synchronously without worker", "[application][import][PLAN-W7-0011]")
{
	check_invalid_document("w70011", std::nullopt);
}

// 원본의 정수 ID(7)는 네이티브에서 컴파일되지 않는다(위 static_assert). 런타임 몫은 값이
// 없는 ID 와 같은 거절 경로다.
TEST_CASE("PLAN-W7-0012 import controller cannot receive a non string document id", "[application][import][PLAN-W7-0012]")
{
	static_assert(!std::is_constructible_v<std::optional<std::string>, int>);
	static_assert(std::is_constructible_v<std::optional<std::string>, std::nullopt_t>);
	check_invalid_document("w70012", std::optional<std::string>{});
}

TEST_CASE("PLAN-W7-0013 import controller silently ignores new request during shutdown", "[application][import][PLAN-W7-0013]")
{
	C_FIXTURE Fixture("w70013");
	Fixture.Document();
	const std::string sPath = Fixture.Write("shutdown-new-request.txt", u8s(u8"종료 뒤에는 시작되지 않는다"));
	const auto pController = Fixture.Controller();
	const S_COUNTS Before = Fixture.Counts();

	pController->BeginShutdown();
	pController->StartImport("shutdown-window", std::string("document-1"), sPath);
	// 종료 중에는 문서 확인도 하지 않는다 - 빈 ID 도 조용히 버린다.
	pController->StartImport("shutdown-window", std::nullopt, sPath);

	REQUIRE(Fixture.Pool.empty());
	REQUIRE(Fixture.Imported.empty());
	REQUIRE(Fixture.Failed.empty());
	REQUIRE(Fixture.Completions.empty());
	REQUIRE(Fixture.Failures.empty());
	const std::string sWarning = u8s(u8"종료 중인 가져오기 요청을 시작하지 않습니다: window=shutdown-window");
	REQUIRE(Fixture.Warnings() == std::vector<std::string>{ sWarning, sWarning });
	REQUIRE(Fixture.Counts() == Before);
}

TEST_CASE("PLAN-W7-0014 shutdown discards prepared import before database commit", "[application][import][PLAN-W7-0014]")
{
	C_FIXTURE Fixture("w70014");
	Fixture.Document();
	const std::string sPath = Fixture.Write("shutdown-before-commit.txt", u8s(u8"확정 전에 폐기할 카드"));
	const auto pController = Fixture.Controller();
	const S_COUNTS Before = Fixture.Counts();

	pController->StartImport("pre-commit-window", std::string("document-1"), sPath);
	REQUIRE(Fixture.Pool.size() == 1);
	pController->BeginShutdown();
	Fixture.Complete();

	REQUIRE(Fixture.Pool.empty());
	REQUIRE(pController->PendingCount() == 0);
	REQUIRE(Fixture.Bodies("document-1").empty());
	REQUIRE(Fixture.Counts() == Before);
	REQUIRE(Fixture.Completions.empty());
	REQUIRE(Fixture.Failures.empty());
	REQUIRE(Fixture.Imported.empty());
	REQUIRE(Fixture.Failed.empty());
	REQUIRE(Fixture.Warnings() == std::vector<std::string>{
		u8s(u8"종료 중인 가져오기 준비 결과를 폐기합니다: window=pre-commit-window") });
}

TEST_CASE("PLAN-W7-0015 shutdown discards worker failure without signal or router", "[application][import][PLAN-W7-0015]")
{
	C_FIXTURE Fixture("w70015");
	Fixture.Document();
	const std::string sMissing = Fixture.Child("shutdown-worker-failure-missing.txt");
	REQUIRE_FALSE(std::filesystem::exists(sMissing));
	const auto pController = Fixture.Controller();
	const S_COUNTS Before = Fixture.Counts();

	pController->StartImport("shutdown-failure-window", std::string("document-1"), sMissing);
	REQUIRE(Fixture.Pool.size() == 1);
	REQUIRE(pController->PendingCount() == 1);
	pController->BeginShutdown();
	Fixture.Complete();

	REQUIRE(Fixture.Pool.empty());
	REQUIRE(pController->PendingCount() == 0);
	REQUIRE(Fixture.Failed.empty());
	REQUIRE(Fixture.Failures.empty());
	REQUIRE(Fixture.Completions.empty());
	REQUIRE(Fixture.Imported.empty());
	REQUIRE(Fixture.Bodies("document-1").empty());
	REQUIRE(Fixture.Counts() == Before);
	REQUIRE(Fixture.Warnings() == std::vector<std::string>{
		u8s(u8"종료 중인 가져오기 실패 결과를 폐기합니다: window=shutdown-failure-window") });
}

TEST_CASE("PLAN-W7-0016 committed import finishes routing after shutdown begins", "[application][import][PLAN-W7-0016][WTL-CAP-PL-017][WTL-CAP-NC-028]")
{
	C_FIXTURE Fixture("w70016");
	Fixture.Document();
	const std::string sPath = Fixture.Write("shutdown-after-commit.txt", u8s(u8"확정 뒤에는 끝까지 라우팅할 카드"));
	application::C_IMPORT_CONTROLLER* pController = nullptr;
	std::vector<std::string> Published;
	Fixture.OnCompletion = [&](const std::string&, const std::vector<domain::S_CARD>& _Cards)
	{
		Fixture.Order.push_back("bus");
		Published.push_back(_Cards.back().sDocumentId);
	};
	auto Ports = Fixture.Ports();
	const auto Real = Ports.Creator;
	Ports.Creator = [&, Real](const std::string& _sDocument, const std::string& _sText,
		std::vector<domain::S_CARD>* _pOut, std::string* _psError)
	{
		const bool bResult = Real(_sDocument, _sText, _pOut, _psError);
		Fixture.Order.push_back("db-commit");
		pController->BeginShutdown();
		return(bResult);
	};
	const auto pOwned = Fixture.Controller(std::move(Ports));
	pController = pOwned.get();

	pController->StartImport("post-commit-window", std::string("document-1"), sPath);
	Fixture.Complete();

	std::vector<domain::S_CARD> Created;
	REQUIRE(Fixture.Repo().ListCards("document-1", &Created) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Fixture.Bodies("document-1") == std::vector<std::string>{ u8s(u8"확정 뒤에는 끝까지 라우팅할 카드") });
	REQUIRE(Fixture.Order == std::vector<std::string>{ "db-commit", "completion-router", "bus", "imported" });
	REQUIRE(Fixture.Completions.size() == 1);
	REQUIRE(Fixture.Completions[0].first == "post-commit-window");
	REQUIRE(Fixture.Completions[0].second == Created);
	REQUIRE(Published == std::vector<std::string>{ "document-1" });
	REQUIRE(Fixture.Imported == std::vector<std::vector<domain::S_CARD>>{ Created });
	REQUIRE(Fixture.Failures.empty());
	REQUIRE(Fixture.Failed.empty());
}

TEST_CASE("PLAN-W7-0017 import controller routes database commit failure once without modal", "[application][import][PLAN-W7-0017]")
{
	C_FIXTURE Fixture("w70017");
	const std::string sPath = Fixture.Write("missing-document.txt", u8s(u8"존재하지 않는 문서로 갈 카드"));
	const auto pController = Fixture.Controller();
	const S_COUNTS Before = Fixture.Counts();

	pController->StartImport("db-failure-window", std::string("missing-document"), sPath);
	Fixture.Complete();

	REQUIRE(Fixture.Failed.size() == 1);
	REQUIRE(Fixture.Failed[0].find(u8s(u8"존재하지 않는 문서입니다: missing-document")) != std::string::npos);
	// 원본 str(KeyError) 문구다.
	REQUIRE(Fixture.Failed[0] == u8s(u8"'존재하지 않는 문서입니다: missing-document'"));
	REQUIRE(Fixture.Failures == std::vector<S_ROUTE>{ { "db-failure-window", Fixture.Failed[0] } });
	REQUIRE(Fixture.Imported.empty());
	REQUIRE(Fixture.Completions.empty());
	REQUIRE(Fixture.Counts() == Before);
}

TEST_CASE("PLAN-W7-0018 import worker generalizes oserror", "[application][import][PLAN-W7-0018]")
{
	C_FIXTURE Fixture("w70018");
	Fixture.Document();
	const auto pController = Fixture.Controller();
	const S_COUNTS Before = Fixture.Counts();

	pController->StartImport("import-window", std::string("document-1"),
		Fixture.Child(u8s(u8"존재하지-않는-파일.data")));
	Fixture.Complete();

	REQUIRE(Fixture.Failed == std::vector<std::string>{ OS_ERROR_MESSAGE });
	REQUIRE(Fixture.Failures == std::vector<S_ROUTE>{ { "import-window", OS_ERROR_MESSAGE } });
	REQUIRE(Fixture.Imported.empty());
	REQUIRE(Fixture.Completions.empty());
	REQUIRE(Fixture.Counts() == Before);
	REQUIRE(Fixture.Bodies("document-1").empty());
}

// 대응 원본: tests/integration/test_import.py::test_import_rejects_one_byte_over_limit_after_bounded_read (컨트롤러 경유 부분)
TEST_CASE("IMPORT-CTRL oversized file reports the per file limit after a bounded read", "[application][import]")
{
	C_FIXTURE Fixture("ctrl_limit");
	Fixture.Document();
	const std::string sPath = Fixture.Write("oversized.data",
		std::string(application::MAX_IMPORT_FILE_BYTES + 1, 'x'));
	const auto pController = Fixture.Controller();

	pController->StartImport("import-window", std::string("document-1"), sPath);
	Fixture.Complete();

	REQUIRE(Fixture.Failed == std::vector<std::string>{ u8s(u8"파일당 4 MiB 상한을 초과했습니다.") });
	REQUIRE(Fixture.Reads.size() == 1);
	REQUIRE(Fixture.Reads[0].nRequested == application::MAX_IMPORT_FILE_BYTES + 1);
	REQUIRE(Fixture.Reads[0].nReturned == application::MAX_IMPORT_FILE_BYTES + 1);
	REQUIRE(Fixture.Bodies("document-1").empty());
}

// 대응 원본: tests/integration/test_import.py::test_decode_import_bytes_honors_bom_utf8_and_fixed_ansi_fallback (컨트롤러 경유 부분)
TEST_CASE("IMPORT-CTRL decodes with the legacy fallback and keeps one card per file", "[application][import]")
{
	C_FIXTURE Fixture("ctrl_cp949");
	Fixture.Document();
	// CP949 "가" 두 문단 - 가져오기는 나누지 않는다.
	const std::string sPath = Fixture.Write("ansi.txt", "\xB0\xA1\r\n\r\n\xB0\xA1");
	const auto pController = Fixture.Controller();

	pController->StartImport("import-window", std::string("document-1"), sPath);
	Fixture.Complete();

	REQUIRE(Fixture.Bodies("document-1") == std::vector<std::string>{ u8s(u8"가\r\n\r\n가") });
	REQUIRE(Fixture.Count("capture_operations") == 1);
}

// 대응 원본 없음. 원본은 QObject 수명이 늦은 신호를 끊고, 네이티브는 컨트롤러가 직접 막는다.
TEST_CASE("IMPORT-CTRL drops a result that arrives after the controller is gone", "[application][import]")
{
	C_FIXTURE Fixture("ctrl_gone");
	Fixture.Document();
	const std::string sPath = Fixture.Write("late.txt", u8s(u8"늦게 도착"));
	std::deque<application::ImportTask> Owner;
	auto Ports = Fixture.Ports();
	Ports.OwnerPoster = [&Owner](application::ImportTask _Task) { Owner.push_back(std::move(_Task)); };
	auto pController = Fixture.Controller(std::move(Ports));

	pController->StartImport("import-window", std::string("document-1"), sPath);
	Fixture.Complete();
	REQUIRE(Owner.size() == 1);
	pController.reset();
	Owner.front()();

	REQUIRE(Fixture.Bodies("document-1").empty());
	REQUIRE(Fixture.Completions.empty());
	REQUIRE(Fixture.Failures.empty());
}

// 대응 원본 없음. 작업 스레드를 띄우지 못하는 경로는 네이티브 실행기 이음매에만 있다.
TEST_CASE("IMPORT-CTRL reports a task runner that cannot start", "[application][import]")
{
	C_FIXTURE Fixture("ctrl_runner");
	Fixture.Document();
	auto Ports = Fixture.Ports();
	Ports.TaskRunner = [](application::ImportTask) { throw std::runtime_error("thread"); };
	const auto pController = Fixture.Controller(std::move(Ports));

	pController->StartImport("import-window", std::string("document-1"), Fixture.Child("x.txt"));

	REQUIRE(pController->PendingCount() == 0);
	REQUIRE(Fixture.Failed == std::vector<std::string>{ OS_ERROR_MESSAGE });
	REQUIRE(Fixture.Failures.size() == 1);
}

// 대응 원본: tests/integration/test_import.py::test_card_service_rejects_extended_whitespace_without_side_effects (문구 부분)
TEST_CASE("IMPORT-CTRL card creator port reports the original texts", "[application][import]")
{
	C_FIXTURE Fixture("ctrl_creator");
	Fixture.Document();
	const auto Creator = application::MakeImportCardsCreator(Fixture.Service(), Fixture.Db(), Fixture.Parser());
	std::vector<domain::S_CARD> Cards;
	std::string sError;

	REQUIRE_FALSE(Creator("document-1", "\v\f", &Cards, &sError));
	REQUIRE(sError == u8s(u8"빈 문자열 또는 공백만 있는 입력은 저장할 수 없습니다."));
	// 원본은 빈 입력 판정이 문서 확인보다 앞선다.
	REQUIRE_FALSE(Creator("nowhere", "\v\f", &Cards, &sError));
	REQUIRE(sError == u8s(u8"빈 문자열 또는 공백만 있는 입력은 저장할 수 없습니다."));
	REQUIRE_FALSE(Creator("nowhere", "body", &Cards, &sError));
	REQUIRE(sError == u8s(u8"'존재하지 않는 문서입니다: nowhere'"));
	REQUIRE(Creator("document-1", "body", &Cards, &sError));
	REQUIRE(Cards.size() == 1);
	REQUIRE(Cards[0].eSource == domain::E_CARD_SOURCE::Import);
}
