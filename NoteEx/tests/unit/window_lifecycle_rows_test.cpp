#include <catch_amalgamated.hpp>

#include "pynote/core/application/window_lifecycle.h"

#include <stdexcept>
#include <string>
#include <vector>

namespace
{
	namespace application = pynote::core::application;

	application::S_WINDOW_LIFECYCLE_PARTICIPANT participant(
		application::WINDOW_TOKEN _Token, std::vector<std::string>& _Log)
	{
		const auto Append = [&_Log, _Token](const char* _pszStep)
		{
			_Log.push_back(std::string(_pszStep) + ":" + std::to_string(_Token));
		};
		return {
			_Token,
			[Append]() { Append("protect"); return(true); },
			[Append]() { Append("leave"); return(application::E_LEAVE_RESULT::ApprovedClean); },
			[Append]() { Append("persist"); return(true); },
			[Append]() { Append("cleanup"); return(true); },
			[Append]() { Append("delete"); },
			[Append]() { Append("release"); },
			[Append]() { Append("destroy"); },
		};
	}

	// 정리가 실패한 창을 닫고, 정리 뒤 단계가 그대로 도는지와 실패가 기록되는지를 본다.
	void close_with_failed_cleanup(std::function<bool()> _Cleanup, bool _bThrew)
	{
		application::C_WINDOW_LIFECYCLE Lifecycle;
		std::vector<std::string> Log;
		auto Window = participant(1, Log);
		Window.Cleanup = std::move(_Cleanup);
		REQUIRE(Lifecycle.CloseWindow(Window, false));
		CHECK(Log == std::vector<std::string>{
			"protect:1", "leave:1", "persist:1", "delete:1", "release:1", "destroy:1" });
		CHECK(Lifecycle.CleanupFailures() ==
			std::vector<application::S_WINDOW_CLEANUP_FAILURE>{ { 1, _bThrew } });
		CHECK(Lifecycle.AcceptsNewWindows());
	}
}

TEST_CASE("PLAN-W3-0032 a cleanup that reports failure never blocks a window close", "[W3-multi-window-lifecycle][PLAN-W3-0032]")
{
	close_with_failed_cleanup([]() { return(false); }, false);
}

TEST_CASE("PLAN-W3-0033 a cleanup that throws never blocks a window close", "[W3-multi-window-lifecycle][PLAN-W3-0033]")
{
	close_with_failed_cleanup([]() -> bool { throw std::runtime_error("injected delete"); }, true);
}

TEST_CASE("PLAN-W3-0036 the last window still closes when the page cleanup entry point throws", "[W3-multi-window-lifecycle][PLAN-W3-0036]")
{
	application::C_WINDOW_LIFECYCLE Lifecycle;
	std::vector<std::string> Log;
	auto Window = participant(7, Log);
	Window.Cleanup = []() -> bool { throw std::runtime_error("injected entry point"); };
	REQUIRE(Lifecycle.CloseWindow(Window, true));
	// 마지막 창이라 복원 기록은 남는다.
	CHECK(Log == std::vector<std::string>{
		"protect:7", "leave:7", "persist:7", "release:7", "destroy:7" });
	CHECK(Lifecycle.CleanupFailures() ==
		std::vector<application::S_WINDOW_CLEANUP_FAILURE>{ { 7, true } });
	CHECK_FALSE(Lifecycle.AcceptsNewWindows());
}

TEST_CASE("a refused application quit has already protected every window", "[W3-multi-window-lifecycle]")
{
	application::C_WINDOW_LIFECYCLE Lifecycle;
	std::vector<std::string> Log;
	auto First = participant(1, Log);
	First.Protect = [&Log]() { Log.push_back("protect-fail:1"); return(false); };
	REQUIRE_FALSE(Lifecycle.QuitApplication({ First, participant(2, Log), participant(3, Log) }));
	CHECK(Log == std::vector<std::string>{ "protect-fail:1", "protect:2", "protect:3" });
	CHECK(Lifecycle.AcceptsNewWindows());
}

TEST_CASE("rebinding a window moves its document ownership", "[W3-multi-window-lifecycle]")
{
	application::C_WINDOW_REGISTRY Registry;
	const auto First = Registry.Register("window-1", "a");
	const auto Second = Registry.Register("window-2", "b");
	REQUIRE(Registry.RebindDocument(First, "c"));
	CHECK(Registry.DocumentOwner("c") == First);
	CHECK_FALSE(Registry.DocumentOwner("a").has_value());
	CHECK(Registry.CanRegisterDocument("a"));
	// 남이 가진 문서로는 바꾸지 못하고 등록도 그대로다.
	CHECK_FALSE(Registry.RebindDocument(First, "b"));
	CHECK(Registry.DocumentOwner("b") == Second);
	CHECK(Registry.DocumentOwner("c") == First);
	CHECK(Registry.RebindDocument(First, "c"));
	CHECK(Registry.RebindDocument(First, std::nullopt));
	CHECK_FALSE(Registry.DocumentOwner("c").has_value());
	REQUIRE(Registry.ReleaseOwnership(Second));
	CHECK_FALSE(Registry.RebindDocument(Second, "d"));
	CHECK_FALSE(Registry.RebindDocument(999, "d"));
}
