#include <catch_amalgamated.hpp>

#include "pynote/harness/app_fixture.h"

#include "Resource.h"
#include "pynote/harness/win32_harness.h"
#include "pynote/platform/win32_device_settings.h"

#include <filesystem>
#include <stdexcept>
#include <string>

namespace
{
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::CheckAppIsolation;

	std::wstring environment(const wchar_t* _pszName)
	{
		wchar_t Buffer[32768] = {};
		const DWORD nLength = ::GetEnvironmentVariableW(
			_pszName, Buffer, static_cast<DWORD>(std::size(Buffer)));
		return(std::wstring(Buffer, nLength));
	}
}

// 픽스처의 존재 이유인 안전 계약이다. 실제 위치는 문자열로만 만들고 열지 않는다.
TEST_CASE("APP-FIXTURE-001 the fixture refuses the real database INI folder and registry", "[app-fixture]")
{
	C_APP_FIXTURE Fixture;
	const auto Isolated = Fixture.Locations();
	REQUIRE(CheckAppIsolation(Isolated, Fixture.Root()).empty());
	const std::wstring sLocalBefore = environment(L"LOCALAPPDATA");

	std::wstring sRealDatabase;
	std::wstring sError;
	REQUIRE(pynote::platform::ResolveWin32DefaultDatabasePath(&sRealDatabase, &sError));

	SECTION("production database")
	{
		Fixture.Locations().Database = sRealDatabase;
	}
	SECTION("empty database path selects the production default")
	{
		Fixture.Locations().Database.clear();
	}
	SECTION("path that climbs out of the fixture folder")
	{
		Fixture.Locations().Database = Fixture.Root() / L".." / L"pynote.sqlite3";
	}
	SECTION("sibling folder sharing the fixture folder name as a prefix")
	{
		Fixture.Locations().Database = std::filesystem::path(Fixture.Root().native() + L"-other") / L"pynote.sqlite3";
	}
	SECTION("production LOCALAPPDATA")
	{
		Fixture.Locations().LocalAppData = sLocalBefore;
	}
	SECTION("production registry root")
	{
		Fixture.Locations().sRegistryRoot = ProductionServices().sSettingsRegistryRoot;
	}
	SECTION("empty registry root opens HKCU itself")
	{
		Fixture.Locations().sRegistryRoot.clear();
	}

	CHECK_FALSE(CheckAppIsolation(Fixture.Locations(), Fixture.Root()).empty());
	CHECK_THROWS_AS(Fixture.Start(), std::runtime_error);
	CHECK_THROWS_AS(Fixture.TryStart(), std::runtime_error);
	CHECK_THROWS_AS(Fixture.WithDatabase([](auto&, auto&) { FAIL("격리 밖 DB 를 열었다"); }), std::runtime_error);
	CHECK_FALSE(Fixture.Running());
	CHECK(environment(L"LOCALAPPDATA") == sLocalBefore);
	CHECK(C_APP_FIXTURE::NativeMainWindowCount() == 0);
	Fixture.Locations() = Isolated;
}

TEST_CASE("APP-FIXTURE-002 an empty settings registry root never reaches HKCU", "[app-fixture]")
{
	CApplication Application{ S_APPLICATION_SERVICES{} };
	pynote::platform::S_WIN32_STARTUP_OPTIONS Options;
	C_APP_FIXTURE Fixture;
	Options.sDatabasePath = Fixture.Locations().Database.native();
	// 거부가 깨져도 실제 INI 에 닿지 않도록 앱 객체를 직접 만드는 이 시험도 위치를 옮겨 둔다.
	const std::wstring sLocalBefore = environment(L"LOCALAPPDATA");
	::SetEnvironmentVariableW(L"LOCALAPPDATA", Fixture.Locations().LocalAppData.c_str());
	const auto eResult = Application.Initialize(::GetModuleHandleW(nullptr), Options);
	::SetEnvironmentVariableW(L"LOCALAPPDATA", sLocalBefore.c_str());
	CHECK(eResult == CApplication::E_INITIALIZE_RESULT::Failure);
	CHECK_FALSE(std::filesystem::exists(Fixture.Locations().Database));
}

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
