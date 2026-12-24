#include <catch_amalgamated.hpp>

#include "pynote/core/application/card_service.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/storage/migration_runner.h"
#include "pynote/core/storage/repositories.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#pragma comment(lib, "NoteExCore")

// 현재 리비전이 없는 카드의 이동·삭제와 두 함수의 충돌 사유(원본 card_service.py move_card·soft_delete).

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;

	class Fixture
	{
	public:
		Fixture()
			: path_(std::filesystem::temp_directory_path()
				/ ("noteex_w1_nullrev_" + std::to_string(::GetCurrentProcessId()) + "_" + std::to_string(++sequence_) + ".db")),
			  repositories_(database_),
			  service_(database_, repositories_, parser_,
				  [this] { ++clockCalls_; if (onClock_) { onClock_(); } return std::int64_t{ 2000 }; },
				  [this] { return "id-" + std::to_string(++ids_); })
		{
			remove_();
			REQUIRE(database_.Open(path_.string()));
			storage::C_MIGRATION_RUNNER runner;
			runner.SetExistingDatabase(false, path_.string());
			REQUIRE(runner.Run(database_) == storage::E_MIGRATE_RESULT::Ok);
			domain::S_DOCUMENT document;
			document.sId = "document-null-revision"; document.sTitle = "doc";
			document.nCreatedAtUs = 1000; document.nUpdatedAtUs = 1000;
			REQUIRE(repositories_.CreateDocument(document) == storage::E_REPO_RESULT::Ok);
		}
		~Fixture() { database_.Close(); remove_(); }

		domain::S_CARD Create(const std::string& body)
		{
			domain::S_CARD card;
			REQUIRE(service_.CreateCard("document-null-revision", body,
				domain::E_CAPTURE_OPERATION_SOURCE::Typing, std::nullopt, &card) == app::E_CARD_SERVICE_RESULT::Ok);
			clockCalls_ = 0;
			return card;
		}
		void DropRevision(const std::string& cardId)
		{
			REQUIRE(database_.Execute("UPDATE cards SET current_revision_id = NULL WHERE id = '" + cardId + "'"));
		}
		domain::S_CARD Stored(const std::string& cardId)
		{
			domain::S_CARD card;
			REQUIRE(repositories_.GetCard(cardId, &card) == storage::E_REPO_RESULT::Ok);
			return card;
		}
		std::size_t EventCount()
		{
			std::vector<domain::S_EDIT_EVENT> events;
			REQUIRE(repositories_.ListEvents("document-null-revision", &events) == storage::E_REPO_RESULT::Ok);
			return events.size();
		}

		storage::C_DATABASE database_;
		std::filesystem::path path_;
		storage::C_REPOSITORIES repositories_;
		domain::C_PARAGRAPH_PARSER parser_;
		app::C_CARD_SERVICE service_;
		std::function<void()> onClock_;
		int clockCalls_ = 0;
		int ids_ = 0;

	private:
		void remove_()
		{
			std::error_code ec;
			std::filesystem::remove(path_, ec);
			std::filesystem::remove(path_.string() + "-wal", ec);
			std::filesystem::remove(path_.string() + "-shm", ec);
		}
		inline static int sequence_ = 0;
	};
}

// 대응 원본 없음. 계약은 card_service.py 의 move_card 가 현재 리비전 없는 카드에 올리는 오류다.
TEST_CASE("현재 리비전이 없는 카드의 이동은 시계 없이 실패한다", "[W1-STORE][core][application][card-service]")
{
	Fixture f;
	const auto first = f.Create("A");
	const auto second = f.Create("B");
	f.DropRevision(second.sId);
	const std::size_t events = f.EventCount();

	for (const std::optional<std::string>& before : { std::optional<std::string>(first.sId),
		std::optional<std::string>(second.sId), std::optional<std::string>() })
	{
		domain::S_CARD out;
		out.sId = "untouched";
		f.database_.SetLastError("");
		CHECK(f.service_.MoveCard(second.sId, before, &out) == app::E_CARD_SERVICE_RESULT::Failed);
		CHECK(f.database_.LastError() == "카드의 현재 리비전이 없습니다: " + second.sId);
		CHECK(out.sId == "untouched");
	}
	CHECK(f.clockCalls_ == 0);
	CHECK(f.EventCount() == events);
	CHECK(f.Stored(second.sId).nPositionKey == second.nPositionKey);
}

// 대응 원본 없음. 계약은 card_service.py 의 soft_delete 가 기대 리비전을 고르는 순서다.
TEST_CASE("현재 리비전이 없는 카드의 삭제는 기대 리비전 유무로 갈린다", "[W1-STORE][core][application][card-service]")
{
	Fixture f;
	const auto card = f.Create("A");
	f.DropRevision(card.sId);
	const std::size_t events = f.EventCount();
	domain::S_CARD out;
	out.sId = "untouched";

	CHECK(f.service_.SoftDelete(card.sId, std::nullopt, false, std::nullopt, &out) == app::E_CARD_SERVICE_RESULT::Failed);
	CHECK(f.database_.LastError() == "카드의 현재 리비전이 없습니다: " + card.sId);
	CHECK(f.clockCalls_ == 0);

	CHECK(f.service_.SoftDelete(card.sId, card.sCurrentRevisionId, false, std::nullopt, &out) == app::E_CARD_SERVICE_RESULT::Conflict);
	CHECK(f.database_.LastError() == "삭제 기준 리비전이 변경되었습니다: " + card.sId);
	CHECK(f.clockCalls_ == 1);
	CHECK(out.sId == "untouched");
	CHECK(f.EventCount() == events);
	CHECK_FALSE(f.Stored(card.sId).nDeletedAtUs.has_value());
}

// 대응 원본 없음. 계약은 card_service.py 의 restore_card 가 휴지통 카드만 받는 것이고,
// 실패가 출력값을 건드리지 않는 것은 이식본의 반환값 규약이다.
TEST_CASE("휴지통에 없는 카드의 복구는 출력값을 건드리지 않고 실패한다", "[W1-STORE][core][application][card-service]")
{
	Fixture f;
	const auto card = f.Create("A");
	const std::size_t events = f.EventCount();
	domain::S_CARD out;
	out.sId = "untouched";

	CHECK(f.service_.RestoreCard(card.sId, &out) == app::E_CARD_SERVICE_RESULT::NotFound);
	CHECK(f.database_.LastError() == "휴지통 카드가 아닙니다: " + card.sId);
	CHECK(f.clockCalls_ == 0);
	CHECK(out.sId == "untouched");
	CHECK(f.EventCount() == events);
	CHECK(f.Stored(card.sId) == card);

	// 쓰기 도중의 실패도 같다.
	domain::S_CARD deleted;
	REQUIRE(f.service_.SoftDelete(card.sId, std::nullopt, false, std::nullopt, &deleted) == app::E_CARD_SERVICE_RESULT::Ok);
	REQUIRE(f.database_.Execute("CREATE TRIGGER fail_touch BEFORE UPDATE ON documents "
		"BEGIN SELECT RAISE(ABORT, 'fail_touch'); END"));
	CHECK(f.service_.RestoreCard(card.sId, &out) == app::E_CARD_SERVICE_RESULT::Failed);
	CHECK(f.database_.LastError() == "fail_touch");
	CHECK(out.sId == "untouched");
	CHECK(f.EventCount() == events + 1);
	CHECK(f.Stored(card.sId).nDeletedAtUs.has_value());
}

// 대응 원본: tests/integration/test_storage_concurrency.py::test_move_rejects_base_changed_by_separate_connection
TEST_CASE("이동 기준이 바뀌면 원본 사유로 충돌한다", "[W1-STORE][core][application][card-service]")
{
	Fixture f;
	const auto first = f.Create("A");
	const auto second = f.Create("B");
	const std::size_t events = f.EventCount();
	f.onClock_ = [&] { f.DropRevision(second.sId); };

	domain::S_CARD out;
	out.sId = "untouched";
	CHECK(f.service_.MoveCard(second.sId, first.sId, &out) == app::E_CARD_SERVICE_RESULT::Conflict);
	CHECK(f.database_.LastError() == "이동 기준 리비전이 변경되었습니다: " + second.sId);
	CHECK(out.sId == "untouched");
	CHECK(f.EventCount() == events);
	CHECK(f.Stored(second.sId).nPositionKey == second.nPositionKey);
}

// 대응 원본: tests/integration/test_storage_concurrency.py::test_empty_cleanup_delete_rejects_concurrent_nonempty_commit
TEST_CASE("빈 본문 조건이 어긋난 삭제는 원본 사유로 충돌한다", "[W1-STORE][core][application][card-service]")
{
	Fixture f;
	const auto card = f.Create("A");
	const std::size_t events = f.EventCount();

	domain::S_CARD out;
	out.sId = "untouched";
	CHECK(f.service_.SoftDelete(card.sId, std::nullopt, true, std::nullopt, &out) == app::E_CARD_SERVICE_RESULT::Conflict);
	CHECK(f.database_.LastError() == "삭제 기준 본문이 비어 있지 않습니다: " + card.sId);
	CHECK(f.clockCalls_ == 1);
	CHECK(out.sId == "untouched");
	CHECK(f.EventCount() == events);
	CHECK_FALSE(f.Stored(card.sId).nDeletedAtUs.has_value());
}
