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

// 아래 세 행은 닫기의 제어 흐름만 본다. 닫을 때 빈 카드를 지우는 동작은 아직 구현되지 않았고
// (C_DOCUMENT_PAGE::Cleanup 은 카드를 지우지 않는다) 정리 참가자는 시험의 대역이다. 원본이 보는
// 카드 잔존·삭제 이벤트 부재·로그는 그 동작이 생긴 뒤에 본다.
// 대응 원본: tests/ui/test_multiwindow.py::test_empty_cleanup_failure_never_blocks_window_or_app_exit[window-false]
TEST_CASE("PLAN-W3-0032 a cleanup that reports failure never blocks a window close (control flow only)", "[W3-multi-window-lifecycle][PLAN-W3-0032]")
{
	close_with_failed_cleanup([]() { return(false); }, false);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_empty_cleanup_failure_never_blocks_window_or_app_exit[window-exception]
TEST_CASE("PLAN-W3-0033 a cleanup that throws never blocks a window close (control flow only)", "[W3-multi-window-lifecycle][PLAN-W3-0033]")
{
	close_with_failed_cleanup([]() -> bool { throw std::runtime_error("injected delete"); }, true);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_window_close_continues_when_page_cleanup_entrypoint_raises
TEST_CASE("PLAN-W3-0036 the last window still closes when the page cleanup entry point throws (control flow only)", "[W3-multi-window-lifecycle][PLAN-W3-0036]")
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

// 대응 원본: 없음. 직접 대응하는 파이썬 시험이 없고 app.py WindowManager.can_quit_application 의 보호 선행을 본다.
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

// 대응 원본: 없음. 직접 대응하는 파이썬 시험이 없고 app.py WindowManager 의 창-문서 소유 표를 본다.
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
