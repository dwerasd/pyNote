#include "backup_test_support.h"

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/drop_import_completion.h"
#include "pynote/core/application/drop_import_plan.h"
#include "pynote/core/application/import_controller.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/platform/win32_import_support.h"

#include <process.h>

// windows.h 의 CreateEvent 매크로가 repositories.h 의 멤버 이름을 바꾸지 않도록 뒤에 넣고 걷는다.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifdef CreateEvent
#undef CreateEvent
#endif

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 원본 tests/ui/test_editor_file_drop.py 의 W6·W7 행 가운데 편집기 없이 판정할 수 있는
// 실행자 몫(카드 생성·후속 동작·보고 문구)이다. 편집기 몫이 남아 있어 행 id 를 시험 이름에
// 싣지 않는다 - 편집기 결선 시험이 행을 닫는다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain      = pynote::core::domain;
	namespace platform    = pynote::platform;
	namespace storage     = pynote::core::storage;

	using backup_support::C_TEMP_TREE;
	using backup_support::u8s;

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
			domain::S_DOCUMENT Document;
			Document.sId = "document-1";
			Document.sTitle = "drop";
			Document.nCreatedAtUs = 1;
			Document.nUpdatedAtUs = 1;
			REQUIRE(m_Repositories.CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
		}

		application::S_DROP_IMPORT_CANDIDATE File(const std::string& _sName, const std::string& _sBytes)
		{
			const std::string sPath = m_Tree.Child(_sName);
			std::ofstream Output(sPath, std::ios::binary | std::ios::trunc);
			Output.write(_sBytes.data(), static_cast<std::streamsize>(_sBytes.size()));
			REQUIRE(Output.good());
			return{ sPath, sPath };
		}

		application::C_DROP_IMPORT_COORDINATOR Coordinator(application::ImportCardCreator _Creator)
		{
			return application::C_DROP_IMPORT_COORDINATOR(m_Pipeline,
				[](const application::S_DROP_IMPORT_CANDIDATE& _Item)
				{
					std::error_code Error;
					if (std::filesystem::is_directory(_Item.sPath, Error)) { return application::E_DROP_PATH_KIND::Directory; }
					if (!std::filesystem::exists(_Item.sPath, Error)) { return application::E_DROP_PATH_KIND::Missing; }
					return application::E_DROP_PATH_KIND::LocalRegularFile;
				},
				[](const std::string& _sFile, std::size_t _nLimit, std::vector<std::uint8_t>* _pOut, std::string* _psError)
				{ return platform::ReadFileBounded(_sFile, _nLimit, _pOut, _psError); },
				[this](bool _bProtectNow) { Gates.push_back(_bProtectNow); return(true); },
				std::move(_Creator));
		}

		application::ImportCardCreator Creator()
		{
			return application::MakeDropImportCardCreator(m_Service, m_Database, m_Parser, &Created);
		}

		application::S_DROP_IMPORT_EXECUTION Drop(std::vector<application::S_DROP_IMPORT_CANDIDATE> _Candidates,
			application::ImportCardCreator _Creator = {})
		{
			const auto Coordinator = this->Coordinator(_Creator ? std::move(_Creator) : this->Creator());
			const application::S_DROP_IMPORT_REQUEST Request{ "window", "document-1", "correlation",
				std::move(_Candidates) };
			return Coordinator.Execute(Coordinator.Prepare(Request));
		}

		std::vector<domain::S_CARD> Cards()
		{
			std::vector<domain::S_CARD> Result;
			REQUIRE(m_Repositories.ListCards("document-1", &Result) == storage::E_REPO_RESULT::Ok);
			return(Result);
		}

		std::string Child(const std::string& _sName) const { return(m_Tree.Child(_sName)); }

		std::vector<bool> Gates;
		std::vector<domain::S_CARD> Created;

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

	std::vector<std::string> bodies(const std::vector<domain::S_CARD>& _Cards)
	{
		std::vector<std::string> Result;
		for (const auto& Card : _Cards) { Result.push_back(Card.sBody); }
		return(Result);
	}

	const std::string TITLE = u8s(u8"파일 드롭 실패");
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_drop_creates_one_card_per_file_in_url_order (편집기 없는 부분)
TEST_CASE("IMPORT-DROP one card per file in url order with one batch of created cards", "[application][import][drop]")
{
	C_FIXTURE Fixture("drop_order");
	const auto Execution = Fixture.Drop({ Fixture.File("third.md", u8s(u8"URL 첫째")),
		Fixture.File("first.txt", u8s(u8"URL 둘째\r\n계속")), Fixture.File("second.md", u8s(u8"URL 셋째")) });

	const std::vector<std::string> Expected{ u8s(u8"URL 첫째"), u8s(u8"URL 둘째\r\n계속"), u8s(u8"URL 셋째") };
	REQUIRE(bodies(Fixture.Cards()) == Expected);
	REQUIRE(bodies(Fixture.Created) == Expected);
	REQUIRE(Fixture.Created == Fixture.Cards());
	REQUIRE(Execution.CreatedCardIds == std::vector<std::string>{ Fixture.Created[0].sId,
		Fixture.Created[1].sId, Fixture.Created[2].sId });
	// 여러 장이면 편집면에 연결하지 않고 마지막 성공 카드만 드러낸다.
	REQUIRE(Execution.ePostAction == application::E_DROP_IMPORT_POST_ACTION::RevealLastCreated);
	REQUIRE(Fixture.Gates == std::vector<bool>{ true });
	REQUIRE_FALSE(application::BuildDropImportReport(Execution).has_value());
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_single_success_among_multiple_files_still_connects_editor (편집기 없는 부분)
TEST_CASE("IMPORT-DROP single success connects and blank files are reported after it", "[application][import][drop]")
{
	C_FIXTURE Fixture("drop_single");
	const auto Execution = Fixture.Drop({ Fixture.File("blank.txt", " \r\n\t"),
		Fixture.File("good.txt", u8s(u8"살아남은 카드")) });

	REQUIRE(bodies(Fixture.Cards()) == std::vector<std::string>{ u8s(u8"살아남은 카드") });
	REQUIRE(Execution.ePostAction == application::E_DROP_IMPORT_POST_ACTION::ConnectOnlyCreated);
	const auto Report = application::BuildDropImportReport(Execution);
	REQUIRE(Report.has_value());
	REQUIRE(Report->sTitle == TITLE);
	REQUIRE(Report->sMessage == u8s(u8"판독 실패:\n- blank.txt: 가져올 비어 있지 않은 문단이 없습니다."));
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_creation_failures_are_aggregated_and_later_files_continue (실패 문구와 후속 동작 부분)
TEST_CASE("IMPORT-DROP creation failures give no post action and one creation section", "[application][import][drop]")
{
	C_FIXTURE Fixture("drop_fail");
	const auto Execution = Fixture.Drop({ Fixture.File("creation-failure.txt", u8s(u8"생성 실패 본문")) },
		[](const std::string&, const std::string&, domain::E_CAPTURE_OPERATION_SOURCE, std::string*,
			std::string* _psError) { *_psError = "boom"; return(false); });

	REQUIRE(Fixture.Cards().empty());
	REQUIRE(Fixture.Gates == std::vector<bool>{ true });
	REQUIRE(Execution.CreatedCardIds.empty());
	REQUIRE(Execution.ePostAction == application::E_DROP_IMPORT_POST_ACTION::None);
	const auto Report = application::BuildDropImportReport(Execution);
	REQUIRE(Report.has_value());
	REQUIRE(Report->sMessage == u8s(u8"생성/연결 실패:\n- creation-failure.txt: boom"));
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_single_import_draft_coordinator_return_and_exception_failures (보고 문구 부분)
TEST_CASE("IMPORT-DROP connection errors join the creation section without file names", "[application][import][drop]")
{
	C_FIXTURE Fixture("drop_connect");
	const auto Execution = Fixture.Drop({ Fixture.File("exception.txt", u8s(u8"연결 실패 카드")) });
	REQUIRE(Fixture.Created.size() == 1);
	REQUIRE(Execution.ePostAction == application::E_DROP_IMPORT_POST_ACTION::ConnectOnlyCreated);

	const std::string sNotOpened = u8s(u8"생성한 카드를 편집면에 연결하지 못했습니다.");
	auto Report = application::BuildDropImportReport(Execution, { sNotOpened });
	REQUIRE(Report.has_value());
	REQUIRE(Report->sMessage == u8s(u8"생성/연결 실패:\n- ") + sNotOpened);

	// 판독 실패와 함께면 빈 줄로 나뉜 두 절이다.
	application::S_DROP_IMPORT_EXECUTION Both = Execution;
	Both.ReadFailures.push_back({ "C:/a/blank.txt", application::E_DROP_IMPORT_FAILURE_KIND::Blank, "blank" });
	Both.CreateFailures.push_back({ "C:\\b\\c.txt", application::E_DROP_IMPORT_FAILURE_KIND::CreateFailed, "why" });
	Report = application::BuildDropImportReport(Both, { "raw" });
	REQUIRE(Report->sMessage == u8s(u8"판독 실패:\n- blank.txt: 가져올 비어 있지 않은 문단이 없습니다.\n\n"
		u8"생성/연결 실패:\n- c.txt: why\n- raw"));
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_drop_rejects_nonlocal_directory_and_missing_urls_before_gate (디렉터리·없는 파일 부분).
// 나머지 문구는 src/pynote/ui/document_page.py 에서 옮겼다.
TEST_CASE("IMPORT-DROP structural limit and read failures use the original wording", "[application][import][drop][WTL-CAP-TI-026]")
{
	C_FIXTURE Fixture("drop_words");
	const std::string sDirectory = Fixture.Child("folder");
	std::filesystem::create_directory(sDirectory);
	const std::string sMissing = Fixture.Child("missing.txt");
	auto Report = application::BuildDropImportReport(Fixture.Drop(
		{ { sDirectory, sDirectory }, { sMissing, sMissing } }));
	REQUIRE(Report->sMessage == u8s(u8"판독 실패:\n- folder: 디렉터리는 가져올 수 없습니다.\n"
		u8"- missing.txt: 파일이 존재하지 않습니다."));
	REQUIRE(Fixture.Gates.empty());

	application::S_DROP_IMPORT_EXECUTION Other;
	Other.ReadFailures = {
		{ "x/device", application::E_DROP_IMPORT_FAILURE_KIND::NotRegular, "structural-reject" },
		{ "x/big.bin", application::E_DROP_IMPORT_FAILURE_KIND::FileTooLarge, "file-too-large" },
		{ "x/locked.txt", application::E_DROP_IMPORT_FAILURE_KIND::ReadFailed, "denied" },
		{ "x/last.bin", application::E_DROP_IMPORT_FAILURE_KIND::TotalTooLarge, "total-too-large" } };
	REQUIRE(application::BuildDropImportReport(Other)->sMessage == u8s(
		u8"판독 실패:\n- device: 일반 파일이 아닙니다.\n- big.bin: 파일당 4 MiB 상한을 초과했습니다.\n"
		u8"- locked.txt: denied\n- last.bin: 드롭 전체 4 MiB 상한을 초과했습니다."));

	std::vector<application::S_DROP_IMPORT_CANDIDATE> Many(21, { sMissing, sMissing });
	REQUIRE(application::BuildDropImportReport(Fixture.Drop(std::move(Many)))->sMessage
		== u8s(u8"판독 실패:\n- 한 번에 20개 파일까지만 드롭할 수 있습니다."));
	const auto Empty = Fixture.Drop({});
	REQUIRE(Empty.CreatedCardIds.empty());
	REQUIRE(application::BuildDropImportReport(Empty)->sMessage
		== u8s(u8"판독 실패:\n- 드롭된 파일이 없습니다."));
}

// 대응 원본: src/pynote/ui/document_page.py 의 _handle_files_dropped(f"{path.name}: {error}").
// 파이썬 시험 트리에 대응 케이스가 없어 pytest node ID 는 W0 T4 역보강 대기다.
TEST_CASE("IMPORT-DROP unreadable files report the original open error text", "[application][import][drop]")
{
	C_FIXTURE Fixture("drop_locked");
	const auto Locked = Fixture.File("locked.txt", "body");
	// 원본 str(Path) 의 repr: 구분자는 '\' 를 겹쳐 쓴다.
	const auto quoted = [](const std::string& _sPath, char _cQuote)
	{
		std::string sResult(1, _cQuote);
		for (const char c : _sPath)
		{
			if (c == '/' || c == '\\') { sResult += "\\\\"; }
			else { sResult += c; }
		}
		sResult += _cQuote;
		return(sResult);
	};
	// 시험 임시 경로는 ASCII 다(C_TEMP_TREE 가 돌려주는 것은 ANSI 문자열이다).
	const HANDLE hLock = ::CreateFileA(Locked.sPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	REQUIRE(hLock != INVALID_HANDLE_VALUE);
	const auto Report = application::BuildDropImportReport(Fixture.Drop({ Locked }));
	::CloseHandle(hLock);
	REQUIRE(Report.has_value());
	REQUIRE(Report->sMessage == u8s(u8"판독 실패:\n- locked.txt: [Errno 13] Permission denied: ")
		+ quoted(Locked.sPath, '\''));

	std::vector<std::uint8_t> Bytes;
	std::string sError;
	const auto read = [&](const std::string& _sPath)
	{
		sError.clear();
		REQUIRE_FALSE(platform::ReadFileBounded(_sPath, 16, &Bytes, &sError));
		return(sError);
	};
	// 2 = 파일 없음, 3 = 경로 없음, 5 = 디렉터리 열기 거부.
	const std::string sMissing = Fixture.Child("missing.txt");
	REQUIRE(read(sMissing) == "[Errno 2] No such file or directory: " + quoted(sMissing, '\''));
	const std::string sNoParent = Fixture.Child("absent/missing.txt");
	REQUIRE(read(sNoParent) == "[Errno 2] No such file or directory: " + quoted(sNoParent, '\''));
	const std::string sDirectory = Fixture.Child("folder");
	std::filesystem::create_directory(sDirectory);
	REQUIRE(read(sDirectory) == "[Errno 13] Permission denied: " + quoted(sDirectory, '\''));
	// 작은따옴표가 있으면 큰따옴표로 감싸고, 인쇄 불가 문자는 이스케이프한다.
	const std::string sQuote = Fixture.Child("it's.txt");
	REQUIRE(read(sQuote) == "[Errno 2] No such file or directory: " + quoted(sQuote, '"'));
	const std::string sHidden = Fixture.Child("nb") + u8s(u8"\u00a0sp\u3000x.txt");
	const std::string sPrefix = quoted(Fixture.Child("nb"), '\'');
	REQUIRE(read(sHidden) == "[Errno 2] No such file or directory: "
		+ sPrefix.substr(0, sPrefix.size() - 1) + "\\xa0sp\\u3000x.txt'");
	// 그 밖의 코드는 네이티브 문구를 그대로 둔다(123 = 잘못된 이름).
	REQUIRE(read(Fixture.Child("a<b.txt")) == "CreateFileW failed: 123");
}

// 대응 원본: src/pynote/ui/document_page.py 의 _report_drop_errors 가 쓰는 Path.name.
// 파이썬 시험 트리에 대응 케이스가 없어 pytest node ID 는 W0 T4 역보강 대기다.
TEST_CASE("IMPORT-DROP report names follow Path name for drive and share roots", "[application][import][drop]")
{
	const auto line = [](const std::string& _sPath)
	{
		application::S_DROP_IMPORT_EXECUTION Execution;
		Execution.ReadFailures.push_back({ _sPath, application::E_DROP_IMPORT_FAILURE_KIND::ReadFailed, "d" });
		const std::string sMessage = application::BuildDropImportReport(Execution)->sMessage;
		return(sMessage.substr(sMessage.find("\n- ") + 3));
	};
	// 기대값은 원본 PureWindowsPath(...).name 실행 결과다.
	for (const char* pszRoot : { "C:/", "C:", "C:\\", "/", "//server/share/", "//server/share",
		"\\\\server\\share\\", "//server", "//?/C:/", "//?/UNC/server/share/" })
	{
		CAPTURE(pszRoot);
		REQUIRE(line(pszRoot) == ": d");
	}
	REQUIRE(line("//server/share/x") == "x: d");
	REQUIRE(line("//server/share/dir/") == "dir: d");
	REQUIRE(line("//server//x") == "x: d");
	REQUIRE(line("//?/C:/a") == "a: d");
	REQUIRE(line("C:x") == "x: d");
	REQUIRE(line("C:/a/b/") == "b: d");
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_import_source_is_recorded_in_card_operation_and_event (카드 출처 부분)
TEST_CASE("IMPORT-DROP card creator port keeps the source and reports the original text", "[application][import][drop]")
{
	C_FIXTURE Fixture("drop_port");
	const auto Creator = Fixture.Creator();
	std::string sCardId;
	std::string sError;
	REQUIRE_FALSE(Creator("nowhere", "body", domain::E_CAPTURE_OPERATION_SOURCE::Import, &sCardId, &sError));
	REQUIRE(sError == u8s(u8"'존재하지 않는 문서입니다: nowhere'"));
	REQUIRE(Fixture.Created.empty());
	REQUIRE(Creator("document-1", "body", domain::E_CAPTURE_OPERATION_SOURCE::Import, &sCardId, &sError));
	REQUIRE(Fixture.Created.size() == 1);
	REQUIRE(sCardId == Fixture.Created[0].sId);
	REQUIRE(Fixture.Created[0].eSource == domain::E_CARD_SOURCE::Import);
}
