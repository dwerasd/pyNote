#include <catch_amalgamated.hpp>

#include "pynote/platform/win32_single_instance.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace
{
	using C_SINGLE_INSTANCE = pynote::platform::C_WIN32_SINGLE_INSTANCE;
	using E_ACQUIRE_RESULT = C_SINGLE_INSTANCE::E_ACQUIRE_RESULT;

	std::filesystem::path database_path(const std::wstring& _sParent)
	{
		static std::atomic<unsigned long> nSequence{ 0 };
		wchar_t TempPath[32768] = {};
		const DWORD nLength = ::GetTempPathW(static_cast<DWORD>(std::size(TempPath)), TempPath);
		return(std::filesystem::path(std::wstring(TempPath, nLength)) /
			(L"NoteEx-instance-row-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
				std::to_wstring(::GetTickCount64()) + L"-" + std::to_wstring(++nSequence)) /
			_sParent / L"one.sqlite3");
	}

	template<typename PREDICATE>
	bool wait_for(PREDICATE _Predicate)
	{
		const ULONGLONG nDeadline = ::GetTickCount64() + 2000;
		while (::GetTickCount64() < nDeadline)
		{
			if (_Predicate()) { return(true); }
			::Sleep(5);
		}
		return(_Predicate());
	}

	bool send(const std::wstring& _sPipeName, std::string_view _sBytes)
	{
		HANDLE hPipe = INVALID_HANDLE_VALUE;
		if (!wait_for([&]()
			{
				hPipe = ::CreateFileW(_sPipeName.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
				return(hPipe != INVALID_HANDLE_VALUE);
			}))
		{
			return(false);
		}
		DWORD nWritten = 0;
		// 제품 클라이언트처럼 서버가 다 읽을 때까지 기다린다 - 그냥 닫으면 서버가 연결을 받기 전에
		// 끊겨 그 바이트가 사라지고, 미완성 줄이 넘어가는 결함을 시험이 못 본다.
		const bool bOk = ::WriteFile(hPipe, _sBytes.data(), static_cast<DWORD>(_sBytes.size()),
			&nWritten, nullptr) != FALSE && nWritten == _sBytes.size() && ::FlushFileBuffers(hPipe) != FALSE;
		::CloseHandle(hPipe);
		return(bOk);
	}

	DWORD handle_count()
	{
		DWORD nCount = 0;
		::GetProcessHandleCount(::GetCurrentProcess(), &nCount);
		return(nCount);
	}
}

// 대응 원본: tests/ui/test_app_smoke.py::test_socket_file_is_removed_only_after_verifiable_stale_age
// 원본은 유닉스 소켓 파일의 나이로 죽은 주인을 가린다. Windows 는 주인이 죽으면 커널이 mutex 를
// 거두므로 그 이름의 존재가 곧 판정이다 - 응답이 없어도 살아 있으면 빼앗지 않는다.
TEST_CASE("PLAN-W3-0003 an unresponsive owner is replaced only after it is verifiably gone", "[W3-single-instance][PLAN-W3-0003]")
{
	const auto Database = database_path(L"stale-owner");
	std::wstring sMutexName;
	{
		C_SINGLE_INSTANCE Probe;
		REQUIRE(Probe.Acquire(Database.native()) == E_ACQUIRE_RESULT::Primary);
		sMutexName = Probe.MutexName();
	}
	const HANDLE hOwner = ::CreateMutexW(nullptr, TRUE, sMutexName.c_str());
	REQUIRE(hOwner != nullptr);

	C_SINGLE_INSTANCE Instance;
	CHECK(Instance.Acquire(Database.native()) == E_ACQUIRE_RESULT::Failure);
	CHECK_FALSE(Instance.LastError().empty());
	const HANDLE hStillOwned = ::OpenMutexW(SYNCHRONIZE, FALSE, sMutexName.c_str());
	CHECK(hStillOwned != nullptr);
	if (hStillOwned) { ::CloseHandle(hStillOwned); }

	::CloseHandle(hOwner);
	CHECK(Instance.Acquire(Database.native()) == E_ACQUIRE_RESULT::Primary);
	CHECK(Instance.MutexName() == sMutexName);
}

// 대응 원본: tests/ui/test_app_smoke.py::test_local_clients_disconnect_signals_and_delete_later[finish]
TEST_CASE("PLAN-W3-0004 a finished client is released with its partial buffer and handles", "[W3-single-instance][PLAN-W3-0004]")
{
	C_SINGLE_INSTANCE Primary;
	const auto Database = database_path(L"finish");
	REQUIRE(Primary.Acquire(Database.native()) == E_ACQUIRE_RESULT::Primary);
	std::atomic<int> nRequests{ 0 };
	std::atomic<int> nMarkers{ 0 };
	Primary.SetNewWindowHandler([&nRequests]() { ++nRequests; });
	Primary.SetOpenFileHandler([&nMarkers](std::wstring) { ++nMarkers; });
	// 서버는 클라이언트를 차례로 처리한다 - 표지가 닿았으면 앞선 줄은 모두 처리됐다.
	const auto Drain = [&](int _nExpectedMarkers)
	{
		C_SINGLE_INSTANCE Marker;
		REQUIRE(Marker.Acquire(Database.native(), { L"C:\\marker.txt" }) == E_ACQUIRE_RESULT::SecondaryNotified);
		REQUIRE(wait_for([&]() { return(nMarkers.load() == _nExpectedMarkers); }));
	};

	// 끊긴 클라이언트의 미완성 줄은 다음 클라이언트로 넘어가지 않는다.
	REQUIRE(send(Primary.PipeName(), "new-"));
	REQUIRE(send(Primary.PipeName(), "window\n"));
	REQUIRE(send(Primary.PipeName(), "new-window\n"));
	Drain(1);
	CHECK(nRequests.load() == 1);

	// 첫 연결이 지연 적재하는 것을 뺀 뒤 센다.
	const int nServed = nRequests.load();
	const DWORD nBefore = handle_count();
	for (int nClient = 0; nClient < 40; ++nClient)
	{
		REQUIRE(send(Primary.PipeName(), "new-window\n"));
	}
	Drain(2);
	CHECK(nRequests.load() == nServed + 40);
	CHECK(wait_for([&]() { return(handle_count() < nBefore + 20); }));
	CHECK(Primary.LastError().empty());
	Primary.Close();
}

// 대응 원본: tests/ui/test_file_open_launch.py::test_notify_existing_keeps_its_single_argument_signature
// 원본은 파이썬 호출 서명(인자 하나)을 본다. C++ 에는 그 대상이 없어 경로 없는 획득이 새 창 요청만
// 보낸다는 것을 파이프 결과로 본다 - 원본과 다른 주장이다.
TEST_CASE("PLAN-W3-9003 the single argument acquire keeps its meaning beside startup paths", "[W3-single-instance][PLAN-W3-9003]")
{
	const auto Database = database_path(L"signature");
	const auto Path = Database.parent_path() / L"메모.txt";
	C_SINGLE_INSTANCE Primary;
	REQUIRE(Primary.Acquire(Database.native()) == E_ACQUIRE_RESULT::Primary);
	std::atomic<int> nWindows{ 0 };
	std::mutex Lock;
	std::vector<std::wstring> Paths;
	Primary.SetNewWindowHandler([&]() { ++nWindows; });
	Primary.SetOpenFileHandler([&](std::wstring _sPath)
	{
		const std::lock_guard Guard(Lock);
		Paths.push_back(std::move(_sPath));
	});
	const auto PathCount = [&]() { const std::lock_guard Guard(Lock); return(Paths.size()); };

	C_SINGLE_INSTANCE WithoutPaths;
	REQUIRE(WithoutPaths.Acquire(Database.native()) == E_ACQUIRE_RESULT::SecondaryNotified);
	REQUIRE(wait_for([&]() { return(nWindows.load() == 1); }));
	CHECK(PathCount() == 0);

	C_SINGLE_INSTANCE WithPaths;
	REQUIRE(WithPaths.Acquire(Database.native(), { Path.native() }) == E_ACQUIRE_RESULT::SecondaryNotified);
	REQUIRE(wait_for([&]() { return(PathCount() == 1); }));
	CHECK(Paths[0] == Path.native());
	CHECK(nWindows.load() == 1);
}
