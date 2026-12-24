#include <catch_amalgamated.hpp>

#include "pynote/harness/app_fixture.h"

#include "Resource.h"
#include "pynote/harness/win32_harness.h"
#include "pynote/platform/win32_device_settings.h"

#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>

namespace
{
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::CheckAppIsolation;
	using pynote::harness::S_APP_LOCATIONS;

	std::wstring environment(const wchar_t* _pszName)
	{
		wchar_t Buffer[32768] = {};
		const DWORD nLength = ::GetEnvironmentVariableW(
			_pszName, Buffer, static_cast<DWORD>(std::size(Buffer)));
		return(std::wstring(Buffer, nLength));
	}

	// 살아 있는 동안 LOCALAPPDATA 를 옮긴다. 단언이 실패해 빠져나가도 되돌린다.
	class C_LOCAL_APP_DATA_REDIRECT final
	{
	public:
		explicit C_LOCAL_APP_DATA_REDIRECT(const std::filesystem::path& _Path)
		{
			const std::wstring sBefore = environment(L"LOCALAPPDATA");
			if (!sBefore.empty()) { m_sBefore = sBefore; }
			REQUIRE(::SetEnvironmentVariableW(L"LOCALAPPDATA", _Path.c_str()) != FALSE);
		}
		~C_LOCAL_APP_DATA_REDIRECT()
		{
			::SetEnvironmentVariableW(L"LOCALAPPDATA", m_sBefore ? m_sBefore->c_str() : nullptr);
		}
		C_LOCAL_APP_DATA_REDIRECT(const C_LOCAL_APP_DATA_REDIRECT&) = delete;
		C_LOCAL_APP_DATA_REDIRECT& operator=(const C_LOCAL_APP_DATA_REDIRECT&) = delete;

	private:
		std::optional<std::wstring> m_sBefore;
	};

	struct S_REMOVE_FOLDER
	{
		std::filesystem::path Folder;
		~S_REMOVE_FOLDER()
		{
			std::error_code Error;
			if (!Folder.empty()) { std::filesystem::remove_all(Folder, Error); }
		}
	};
}

// 대응 원본: 없음 - 시험 하네스 자체의 격리 계약이다.
// 사용자의 실제 위치(DB, LOCALAPPDATA, 레지스트리 뿌리)는 판정 함수 CheckAppIsolation 에 넘기는
// 사본에만 담고 치명 단언으로 본다. 픽스처 객체와 Start/TryStart/WithDatabase 에는 TEMP 아래의
// 미끼 위치만 준다 - 판정이 깨져도 사용자 자료에는 닿지 않는다.
TEST_CASE("APP-FIXTURE-001 the fixture refuses the real database INI folder and registry", "[app-fixture]")
{
	S_REMOVE_FOLDER Decoy;	// 픽스처보다 먼저 만들어 픽스처가 내려간 뒤에 지운다.
	C_APP_FIXTURE Fixture;
	const S_APP_LOCATIONS Isolated = Fixture.Locations();
	REQUIRE(CheckAppIsolation(Isolated, Fixture.Root()).empty());
	const std::wstring sLocalBefore = environment(L"LOCALAPPDATA");

	std::wstring sRealDatabase;
	std::wstring sError;
	REQUIRE(pynote::platform::ResolveWin32DefaultDatabasePath(&sRealDatabase, &sError));

	S_APP_LOCATIONS Real = Isolated;
	Real.Database = sRealDatabase;
	REQUIRE_FALSE(CheckAppIsolation(Real, Fixture.Root()).empty());
	Real = Isolated;
	Real.Database.clear();	// 빈 DB 경로는 실제 기본 DB 를 고른다.
	REQUIRE_FALSE(CheckAppIsolation(Real, Fixture.Root()).empty());
	Real = Isolated;
	Real.LocalAppData = sLocalBefore;
	REQUIRE_FALSE(CheckAppIsolation(Real, Fixture.Root()).empty());
	Real = Isolated;
	Real.sRegistryRoot = ProductionServices().sSettingsRegistryRoot;
	REQUIRE_FALSE(CheckAppIsolation(Real, Fixture.Root()).empty());
	Real = Isolated;
	Real.sRegistryRoot.clear();	// 빈 뿌리는 HKCU 자체를 연다.
	REQUIRE_FALSE(CheckAppIsolation(Real, Fixture.Root()).empty());

	// 픽스처 폴더 이름을 앞부분으로 갖는 형제 폴더가 미끼다.
	Decoy.Folder = std::filesystem::path(Fixture.Root().native() + L"-other");
	std::filesystem::create_directories(Decoy.Folder);

	SECTION("database in a sibling folder sharing the fixture folder name as a prefix")
	{
		Fixture.Locations().Database = Decoy.Folder / L"pynote.sqlite3";
	}
	SECTION("database path that climbs out of the fixture folder")
	{
		Fixture.Locations().Database =
			Fixture.Root() / L".." / Decoy.Folder.filename() / L"pynote.sqlite3";
	}
	SECTION("LOCALAPPDATA outside the fixture folder")
	{
		Fixture.Locations().LocalAppData = Decoy.Folder / L"local";
	}
	SECTION("registry root outside the test prefix")
	{
		Fixture.Locations().sRegistryRoot =
			L"Software\\NoteExTestsDecoy\\" + Fixture.Root().filename().native();
	}

	REQUIRE_FALSE(CheckAppIsolation(Fixture.Locations(), Fixture.Root()).empty());
	CHECK_THROWS_AS(Fixture.Start(), std::runtime_error);
	CHECK_THROWS_AS(Fixture.TryStart(), std::runtime_error);
	CHECK_THROWS_AS(Fixture.WithDatabase([](auto&, auto&) { FAIL("격리 밖 DB 를 열었다"); }), std::runtime_error);
	CHECK_FALSE(Fixture.Running());
	CHECK(environment(L"LOCALAPPDATA") == sLocalBefore);
	CHECK(C_APP_FIXTURE::NativeMainWindowCount() == 0);
	Fixture.Locations() = Isolated;
}

// 대응 원본: 없음 - 빈 레지스트리 뿌리를 거부하는 제품 seam 의 계약이다.
TEST_CASE("APP-FIXTURE-002 an empty settings registry root never reaches HKCU", "[app-fixture]")
{
	CApplication Application{ S_APPLICATION_SERVICES{} };
	pynote::platform::S_WIN32_STARTUP_OPTIONS Options;
	C_APP_FIXTURE Fixture;
	Options.sDatabasePath = Fixture.Locations().Database.native();
	// 거부가 깨져도 실제 INI 에 닿지 않도록 앱 객체를 직접 만드는 이 시험도 위치를 옮겨 둔다.
	const C_LOCAL_APP_DATA_REDIRECT Redirect(Fixture.Locations().LocalAppData);
	const auto eResult = Application.Initialize(::GetModuleHandleW(nullptr), Options);
	CHECK(eResult == CApplication::E_INITIALIZE_RESULT::Failure);
	CHECK_FALSE(std::filesystem::exists(Fixture.Locations().Database));
}

// 대응 원본: 없음 - 시험 하네스 자체의 계약이다.
TEST_CASE("APP-FIXTURE-003 the application starts opens closes and shuts down repeatedly in one process", "[app-fixture]")
{
	const std::wstring sLocalBefore = environment(L"LOCALAPPDATA");
	C_APP_FIXTURE Fixture;
	std::string sFirstDocument;
	for (int nRound = 0; nRound < 3; ++nRound)
	{
		CAPTURE(nRound);
		Fixture.Start();
		REQUIRE(Fixture.WindowCount() == 1);
		REQUIRE(Fixture.Window(0).DocumentId().has_value());
		if (nRound == 0) { sFirstDocument = *Fixture.Window(0).DocumentId(); }
		// 같은 임시 DB 를 다시 열었으므로 창 구성이 이어진다.
		CHECK(*Fixture.Window(0).DocumentId() == sFirstDocument);
		CHECK(Fixture.App().Settings().IniPath().find("NoteEx-app-test-") != std::string::npos);

		REQUIRE(Fixture.App().CreateMainWindow());
		REQUIRE(Fixture.WindowCount() == 2);
		CHECK(C_APP_FIXTURE::NativeMainWindowCount() == 2);
		pynote::harness::send_message(Fixture.Window(1).m_hWnd, WM_CLOSE, 0, 0);
		Fixture.Pump();
		CHECK(Fixture.WindowCount() == 1);
		CHECK(C_APP_FIXTURE::NativeMainWindowCount() == 1);

		Fixture.Stop();
		CHECK_FALSE(Fixture.Running());
		CHECK(C_APP_FIXTURE::NativeMainWindowCount() == 0);
		CHECK(environment(L"LOCALAPPDATA") == sLocalBefore);
	}
	CHECK(Fixture.Messages.empty());
}
