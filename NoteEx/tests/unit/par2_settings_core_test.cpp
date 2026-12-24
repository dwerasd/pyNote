#include <catch_amalgamated.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// windows.h 의 CreateEvent 매크로는 repositories.h 의 멤버 이름을 바꾼다 - 다른 TU 와 같은 순서 계약.
#ifdef CreateEvent
#undef CreateEvent
#endif

#include "CSearchDialog.h"
#include "CSettingsDialog.h"

#include "pynote/core/storage/data_policy_store.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/migration_runner.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/platform/win32_device_settings.h"
#include "pynote/platform/win32_file_system.h"

#include <sqlite3/sqlite3.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <limits>
#include <string>
#include <system_error>
#include <vector>

#pragma comment(lib, "NoteExCore")

namespace
{
	namespace domain = pynote::core::domain;
	namespace shell = pynote::shell;
	namespace storage = pynote::core::storage;
	using pynote::platform::C_WIN32_DEVICE_SETTINGS;
	using pynote::platform::C_WIN32_FILE_SYSTEM;

	std::string u8s(const char8_t* _pszText) { return(reinterpret_cast<const char*>(_pszText)); }

	std::atomic<unsigned long> g_nSequence{ 0 };

	std::wstring unique_name(const wchar_t* _pszPrefix)
	{
		return(std::wstring(_pszPrefix) + std::to_wstring(::GetCurrentProcessId()) + L"_" +
			std::to_wstring(::GetTickCount64()) + L"_" + std::to_wstring(++g_nSequence));
	}

	class C_TEMP_DATABASE
	{
	public:
		C_TEMP_DATABASE()
			: m_Path(std::filesystem::temp_directory_path() / (unique_name(L"NoteEx-par2-") + L".db")),
			  m_Repositories(m_Database)
		{
			REQUIRE(m_Database.Open(m_Path.string()));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, m_Path.string());
			REQUIRE(Runner.Run(m_Database) == storage::E_MIGRATE_RESULT::Ok);
		}

		~C_TEMP_DATABASE()
		{
			m_Database.Close();
			std::error_code Error;
			std::filesystem::remove(m_Path, Error);
			std::filesystem::remove(m_Path.string() + "-wal", Error);
			std::filesystem::remove(m_Path.string() + "-shm", Error);
		}

		storage::C_DATABASE& Database() { return(m_Database); }
		storage::C_REPOSITORIES& Repositories() { return(m_Repositories); }

		std::int64_t Scalar(const char* _pszSql)
		{
			sqlite3_stmt* pStmt = nullptr;
			REQUIRE(::sqlite3_prepare_v2(m_Database.Handle(), _pszSql, -1, &pStmt, nullptr) == SQLITE_OK);
			REQUIRE(::sqlite3_step(pStmt) == SQLITE_ROW);
			const std::int64_t nValue = ::sqlite3_column_int64(pStmt, 0);
			::sqlite3_finalize(pStmt);
			return(nValue);
		}

		void Execute(const char* _pszSql)
		{
			INFO(_pszSql);
			REQUIRE(::sqlite3_exec(m_Database.Handle(), _pszSql, nullptr, nullptr, nullptr) == SQLITE_OK);
		}

	private:
		std::filesystem::path m_Path;
		storage::C_DATABASE m_Database;
		storage::C_REPOSITORIES m_Repositories;
	};

	// LOCALAPPDATA 를 임시 폴더로 돌려 실제 사용자 설정을 건드리지 않는다.
	class C_TEMP_APP_DATA
	{
	public:
		C_TEMP_APP_DATA()
			: m_Root(std::filesystem::temp_directory_path() / unique_name(L"NoteEx-par2-appdata-"))
		{
			std::filesystem::create_directories(m_Root);
			const DWORD nRequired = ::GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
			if (nRequired != 0)
			{
				m_sOld.resize(nRequired);
				m_sOld.resize(::GetEnvironmentVariableW(L"LOCALAPPDATA", m_sOld.data(), nRequired));
			}
			REQUIRE(::SetEnvironmentVariableW(L"LOCALAPPDATA", m_Root.c_str()));
		}

		~C_TEMP_APP_DATA()
		{
			::SetEnvironmentVariableW(L"LOCALAPPDATA", m_sOld.empty() ? nullptr : m_sOld.c_str());
			std::error_code Error;
			std::filesystem::remove_all(m_Root, Error);
		}

	private:
		std::filesystem::path m_Root;
		std::wstring m_sOld;
	};
}

TEST_CASE("PLAN-W7-0020 LIKE search matches titles and card bodies at 10000 cards",
	"[par2-search][PLAN-W7-0020]")
{
	C_TEMP_DATABASE Temp;
	auto& Repositories = Temp.Repositories();
	for (const char* pszId : { "search-target", "other" })
	{
		domain::S_DOCUMENT Document;
		Document.sId = pszId;
		Document.sTitle = u8s(u8"purge 검증");
		Document.nCreatedAtUs = 1;
		Document.nUpdatedAtUs = 1;
		REQUIRE(Repositories.CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
	}
	Temp.Execute("BEGIN IMMEDIATE");
	Temp.Execute("INSERT INTO capture_operations("
		"id, document_id, source, split_policy, original_text, "
		"original_hash, original_redacted_at_us, created_at_us) "
		"VALUES ('bulk-operation', 'search-target', 'system', 'keep', NULL, NULL, NULL, 1000)");
	sqlite3_stmt* pInsert = nullptr;
	REQUIRE(::sqlite3_prepare_v2(Temp.Database().Handle(),
		"INSERT INTO cards(id, document_id, operation_id, position_key, capture_seq, "
		"created_at_us, updated_at_us, source, body, body_hash, current_revision_id, deleted_at_us) "
		"VALUES (?1, 'search-target', 'bulk-operation', ?2, ?3, 1000, 1000, 'system', ?4, '', NULL, NULL)",
		-1, &pInsert, nullptr) == SQLITE_OK);
	for (int nIndex = 0; nIndex < 10000; ++nIndex)
	{
		const std::string sId = "bulk-" + std::to_string(nIndex);
		const std::string sBody = nIndex == 9999 ? u8s(u8"검색 바늘") : u8s(u8"카드 ") + std::to_string(nIndex);
		::sqlite3_bind_text(pInsert, 1, sId.c_str(), -1, SQLITE_TRANSIENT);
		::sqlite3_bind_int64(pInsert, 2, static_cast<sqlite3_int64>(nIndex + 1) * 1024);
		::sqlite3_bind_int64(pInsert, 3, nIndex + 1);
		::sqlite3_bind_text(pInsert, 4, sBody.c_str(), -1, SQLITE_TRANSIENT);
		REQUIRE(::sqlite3_step(pInsert) == SQLITE_DONE);
		::sqlite3_reset(pInsert);
	}
	::sqlite3_finalize(pInsert);
	Temp.Execute("COMMIT");

	const auto Started = std::chrono::steady_clock::now();
	std::vector<domain::S_CARD> Cards;
	REQUIRE(Repositories.SearchCards(u8s(u8"검색 바늘"), std::string("search-target"), &Cards) ==
		storage::E_REPO_RESULT::Ok);
	const auto Elapsed = std::chrono::steady_clock::now() - Started;

	REQUIRE(Cards.size() == 1);
	CHECK(Cards.front().sId == "bulk-9999");
	const auto contains = [&Repositories](const std::string& _sQuery, const char* _pszId) {
		std::vector<domain::S_DOCUMENT> Documents;
		REQUIRE(Repositories.SearchDocuments(_sQuery, &Documents) == storage::E_REPO_RESULT::Ok);
		for (const auto& Document : Documents) { if (Document.sId == _pszId) { return(true); } }
		return(false);
	};
	CHECK(contains(u8s(u8"검색 바늘"), "search-target"));
	CHECK(contains(u8s(u8"purge 검증"), "other"));
	CHECK(Elapsed < std::chrono::seconds(5));
}

// 대응 원본: 없음. src/pynote/infrastructure/settings.py 의 DataPolicySettingsStore.save 가 내는 검증
// 문구를 본다. 파이썬 시험 트리에 대응 케이스가 없어 pytest node ID 는 존재하지 않는다.
TEST_CASE("PAR2-SETTINGS data policy save writes the row and rejects the original invalid values",
	"[par2-settings]")
{
	C_TEMP_DATABASE Temp;
	const storage::S_DATA_POLICY_UPDATE Valid{ 3500, "keep", 9, 12.0, 45 };
	REQUIRE(storage::SaveDataPolicy(Temp.Database(), Valid, 1234567));

	const auto Loaded = shell::LoadDataPolicy(Temp.Database());
	REQUIRE(Loaded.has_value());
	CHECK(Loaded->nDraftIdleMs == 3500);
	CHECK(Loaded->sSplitPolicy == "keep");
	CHECK(Loaded->nPreviewLines == 9);
	CHECK(Loaded->dBackupIntervalHours == 12.0);
	CHECK(Loaded->nTrashRetentionDays == 45);
	CHECK(Temp.Scalar("SELECT updated_at_us FROM data_policy_settings WHERE id = 1") == 1234567);

	const auto rejects = [&Temp](storage::S_DATA_POLICY_UPDATE _Update, const std::string& _sMessage) {
		CHECK_FALSE(storage::SaveDataPolicy(Temp.Database(), _Update, 9999999));
		CHECK(Temp.Database().LastError() == _sMessage);
		CHECK(Temp.Scalar("SELECT updated_at_us FROM data_policy_settings WHERE id = 1") == 1234567);
	};
	rejects({ -1, "keep", 9, 12.0, 45 }, u8s(u8"draft 유휴 시간은 0 이상이어야 합니다."));
	rejects({ 3500, "x", 9, 12.0, 45 }, u8s(u8"지원하지 않는 문단 분리 정책입니다: x"));
	rejects({ 3500, "keep", 0, 12.0, 45 }, u8s(u8"미리보기 줄 수는 1 이상이어야 합니다."));
	rejects({ 3500, "keep", 9, 0.0, 45 }, u8s(u8"백업 주기는 0시간보다 커야 합니다."));
	rejects({ 3500, "keep", 9, -1.0, 45 }, u8s(u8"백업 주기는 0시간보다 커야 합니다."));
	rejects({ 3500, "keep", 9, std::numeric_limits<double>::quiet_NaN(), 45 },
		u8s(u8"백업 주기는 0시간보다 커야 합니다."));
	rejects({ 3500, "keep", 9, 12.0, -1 }, u8s(u8"휴지통 보존 기간은 0일 이상이어야 합니다."));

	// 경계값은 원본처럼 받아들인다.
	CHECK(storage::SaveDataPolicy(Temp.Database(), { 0, "split_by_blank_line", 1, 0.001, 0 }, 2));
	const auto Edge = shell::LoadDataPolicy(Temp.Database());
	REQUIRE(Edge.has_value());
	CHECK(Edge->sSplitPolicy == "split_by_blank_line");
	CHECK(Edge->dBackupIntervalHours == 0.001);

	Temp.Execute("DELETE FROM data_policy_settings");
	CHECK_FALSE(storage::SaveDataPolicy(Temp.Database(), Valid, 3));
	CHECK(Temp.Database().LastError() == u8s(u8"data_policy_settings 단일 행이 없습니다."));
}

// 대응 원본: 없음. 원본의 QSettings.setValue 자리인 네이티브 INI 의 형식 표를 본다. pytest node ID 는
// 존재하지 않는다.
TEST_CASE("PAR2-SETTINGS device string and double setters persist registered keys only",
	"[par2-settings]")
{
	C_TEMP_APP_DATA AppData;
	C_WIN32_FILE_SYSTEM FileSystem;
	const std::wstring sRegistry = L"Software\\pyNote\\par2Tests\\" + unique_name(L"none_");
	{
		C_WIN32_DEVICE_SETTINGS Settings(FileSystem, sRegistry);
		REQUIRE(Settings.Initialize());
		REQUIRE(Settings.SetString("display/time_format", L"yyyy년 M월 d일"));
		REQUIRE(Settings.SetString("editor/font_family", L""));
		REQUIRE(Settings.SetDouble("editor/line_spacing", 1.5));

		CHECK_FALSE(Settings.SetString("editor/font_size", L"15"));
		CHECK_FALSE(Settings.SetString("draft/idle_seconds", L"2"));
		CHECK_FALSE(Settings.SetString("display/timezone", std::wstring(1, static_cast<wchar_t>(0xd800))));
		CHECK_FALSE(Settings.SetDouble("editor/font_size", 1.0));
		CHECK_FALSE(Settings.SetDouble("editor/line_spacing", std::numeric_limits<double>::infinity()));
		CHECK_FALSE(Settings.SetDouble("cards/preview_lines", 3.0));
		CHECK_FALSE(Settings.LastError().empty());
		CHECK_FALSE(Settings.Contains("draft/idle_seconds"));
		CHECK_FALSE(Settings.Contains("cards/preview_lines"));
		REQUIRE(Settings.Sync());
	}
	C_WIN32_DEVICE_SETTINGS Reopened(FileSystem, sRegistry);
	REQUIRE(Reopened.Initialize());
	std::wstring sValue;
	REQUIRE(Reopened.GetString("display/time_format", &sValue));
	CHECK(sValue == L"yyyy년 M월 d일");
	REQUIRE(Reopened.GetString("editor/font_family", &sValue));
	CHECK(sValue.empty());
	double dValue = 0.0;
	REQUIRE(Reopened.GetDouble("editor/line_spacing", &dValue));
	CHECK(dValue == 1.5);
	// 거절한 쓰기는 초기화 기본값을 건드리지 않았다.
	std::int64_t nFontSize = 0;
	REQUIRE(Reopened.GetInteger("editor/font_size", &nFontSize));
	CHECK(nFontSize == 11);
	REQUIRE(Reopened.GetString("display/timezone", &sValue));
	CHECK(sValue == L"system");
}

// 대응 원본: 없음. 원본 QSpinBox/QDoubleSpinBox 의 validate()·setValue() 를 실측한 표다. pytest node ID 는
// 존재하지 않는다.
TEST_CASE("PAR2-SETTINGS numeric input follows the Qt spin box validator", "[par2-settings]")
{
	using shell::E_NUMERIC_INPUT;
	struct S_CASE { const wchar_t* pszText; E_NUMERIC_INPUT eExpected; };
	const auto run = [](const shell::S_NUMERIC_SPEC& _Spec, const std::vector<S_CASE>& _Cases) {
		for (const auto& Case : _Cases)
		{
			INFO(_Spec.dMinimum << ".." << _Spec.dMaximum << " '" <<
				Catch::StringMaker<std::wstring>::convert(Case.pszText) << "'");
			double dValue = 0.0;
			CHECK(shell::ValidateNumericText(Case.pszText, _Spec, &dValue) == Case.eExpected);
		}
	};
	constexpr auto Bad = E_NUMERIC_INPUT::Invalid;
	constexpr auto Mid = E_NUMERIC_INPUT::Intermediate;
	constexpr auto Good = E_NUMERIC_INPUT::Acceptable;
	// 아래 판정은 전부 원본 위젯의 validate() 실측값이다.
	run({ 8.0, 72.0, 1.0, 0 }, { { L"", Mid }, { L"-", Bad }, { L"+", Mid }, { L"0", Mid }, { L"5", Mid },
		{ L"007", Mid }, { L"8", Good }, { L"08", Good }, { L"72", Good }, { L" 9", Good }, { L"9 ", Good },
		{ L"0008", Good }, { L"+9", Good }, { L"73", Bad }, { L"100", Bad }, { L"-1", Bad }, { L"a", Bad },
		{ L"1.0", Bad }, { L"1,0", Bad } });
	run({ 0.0, 3650.0, 1.0, 0 }, { { L"1,", Good }, { L"1,0", Good }, { L"1,000", Good }, { L",", Bad },
		{ L",1", Good }, { L"10,00", Good }, { L"1,,000", Bad }, { L"3,650", Good }, { L"1.000", Bad },
		{ L"3651", Bad }, { L"-0", Bad }, { L"00", Good }, { L"1 000", Bad }, { L"++1", Bad } });
	run({ 0.8, 3.0, 0.1, 2 }, { { L"", Mid }, { L".", Mid }, { L"0", Mid }, { L"0.", Mid }, { L"0.7", Mid },
		{ L"0.8", Good }, { L".9", Good }, { L"1.", Good }, { L"1.25", Good }, { L"3.0", Good },
		{ L"1.255", Bad }, { L"3.01", Bad }, { L"4", Bad }, { L"1,5", Bad }, { L"1e1", Bad }, { L"-1", Bad } });
	run({ 0.25, 8760.0, 1.0, 2 }, { { L"0", Mid }, { L"0.2", Mid }, { L"00.25", Good }, { L"1,000.5", Good },
		{ L",1", Bad }, { L"8,760.00", Good }, { L"8,760.5", Bad }, { L"8761", Bad }, { L"0.250", Bad } });
	double dValue = 0.0;
	REQUIRE(shell::ValidateNumericText(L"1,0", { 0.25, 8760.0, 1.0, 2 }, &dValue) == Good);
	CHECK(dValue == 10.0);

	const shell::S_NUMERIC_SPEC Idle{ 0.1, 60.0, 0.5, 2 };
	CHECK(shell::BoundNumericValue(0.05, Idle) == 0.1);
	CHECK(shell::BoundNumericValue(1.234, Idle) == 1.23);
	CHECK(shell::BoundNumericValue(1.235, Idle) == 1.24);
	CHECK(shell::BoundNumericValue(2.675, Idle) == 2.67);
	CHECK(shell::BoundNumericValue(100.0, Idle) == 60.0);
	CHECK(shell::BoundNumericValue(-5.0, Idle) == 0.1);
	CHECK(shell::BoundNumericValue(std::numeric_limits<double>::quiet_NaN(), Idle) == 0.1);
	CHECK(shell::FormatNumericValue(24.0, { 0.25, 8760.0, 1.0, 2 }) == L"24.00");
	CHECK(shell::FormatNumericValue(11.0, { 8.0, 72.0, 1.0, 0 }) == L"11");
}

// 대응 원본: 없음. 원본 QLineEdit 는 조합 중인 글자를 textChanged 에 싣지 않는다. pytest node ID 는
// 존재하지 않는다.
TEST_CASE("PAR2-SEARCH committed query text excludes the composing syllable", "[par2-search]")
{
	using shell::CommittedQueryText;
	CHECK(CommittedQueryText(L"abc", 3, L"") == L"abc");
	CHECK(CommittedQueryText(L"가나ㄷ", 3, L"ㄷ") == L"가나");
	// 캐럿이 조합 글자 앞에 남는 입력기.
	CHECK(CommittedQueryText(L"가나ㄷ", 2, L"ㄷ") == L"가나");
	CHECK(CommittedQueryText(L"가ㄷ나", 2, L"ㄷ") == L"가나");
	CHECK(CommittedQueryText(L"한", 1, L"한").empty());
	// 캐럿 곁에 없는 조합 문자열은 본문을 건드리지 않는다.
	CHECK(CommittedQueryText(L"ㄷ가나", 3, L"ㄷ") == L"ㄷ가나");
	CHECK(CommittedQueryText(L"가", 9, L"가나다") == L"가");
}
