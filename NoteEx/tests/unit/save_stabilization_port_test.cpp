#include "draft_port_test_support.h"

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/history_service.h"
#include "pynote/core/domain/paragraph_parser.h"

#include <iterator>

#pragma comment(lib, "NoteExCore")

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	namespace dt = draft_port_test;
	using dt::Utf8;

	constexpr const char* FORCE_EXIT_CHILD = "draft forced exit child process";

	std::string SavedBody() { return Utf8(u8"기존 확정 본문"); }

	domain::S_CARD SaveCard(dt::Store& _Store)
	{
		return dt::CreateCard(_Store.repositories, 1, SavedBody(), Utf8(u8"저장 테스트"));
	}

	std::unique_ptr<app::C_DRAFT_COORDINATOR> Drafts(app::I_DRAFT_STORE& _Store, const std::string& _sId,
		dt::Options _Options = {})
	{
		_Options.wall = [] { return std::int64_t{ 3000 }; };
		_Options.ids = dt::FixedId(_sId);
		return dt::MakeCoordinator(_Store, _Options);
	}

	std::unique_ptr<app::C_SAVE_COORDINATOR> Saver(dt::Store& _Store, app::C_DRAFT_COORDINATOR& _Drafts,
		const std::string& _sPrefix)
	{
		return std::make_unique<app::C_SAVE_COORDINATOR>(_Store.database, _Store.repositories, _Drafts,
			[] { return std::int64_t{ 4000 }; }, dt::Ids(_sPrefix));
	}

	// 원본 stabilization 의 _document 와 CardService. 카드 저장 시각·ID 는 값 자체가 계약이 아니다.
	struct Stabilization
	{
		explicit Stabilization(storage::C_DATABASE& _Database, storage::C_REPOSITORIES& _Repositories)
			: cards(_Database, _Repositories, parser,
				[now = std::make_shared<std::int64_t>(1000000)] { return ++*now; }, dt::Ids("card-data"))
		{
		}

		domain::C_PARAGRAPH_PARSER parser;
		app::C_CARD_SERVICE cards;
	};

	domain::S_CARD ServiceCard(app::C_CARD_SERVICE& _Cards, const std::string& _sDocumentId, const std::string& _sText)
	{
		domain::S_CARD card;
		REQUIRE(_Cards.CreateCard(_sDocumentId, _sText, domain::E_CAPTURE_OPERATION_SOURCE::Typing,
			std::nullopt, &card) == app::E_CARD_SERVICE_RESULT::Ok);
		return card;
	}
}

// 대응 원본: tests/integration/test_save_coordinator.py::test_save_updates_card_only_after_atomic_commit
TEST_CASE("PLAN-W6-0001 save updates the card only after the atomic commit", "[w6][application][PLAN-W6-0001]")
{
	dt::Store store;
	const auto card = SaveCard(store);
	auto drafts = Drafts(store.drafts, "draft-1");
	auto saver = Saver(store, *drafts, "save");
	REQUIRE(drafts->OpenCard(card).Session);
	drafts->UpdateSession("draft-1", Utf8(u8"새 확정 본문"), 7);
	drafts->ProtectNow("draft-1");

	REQUIRE(dt::StoredCard(store.repositories, card.sId) == card);
	const auto result = saver->Save("draft-1");

	REQUIRE(result.eOutcome == app::E_SAVE_OUTCOME::Saved);
	REQUIRE(result.Card);
	REQUIRE(result.Card->sBody == Utf8(u8"새 확정 본문"));
	REQUIRE(result.Card->nCreatedAtUs == card.nCreatedAtUs);
	REQUIRE(result.Card->nCaptureSeq == card.nCaptureSeq);
	REQUIRE(result.Card->nUpdatedAtUs == 4000);
	REQUIRE(result.Card->sCurrentRevisionId == std::optional<std::string>("save-1"));
	REQUIRE(dt::StoredCard(store.repositories, card.sId) == *result.Card);
	REQUIRE(dt::Revisions(store.repositories, card.sId).size() == 2);
	const auto events = dt::Events(store.repositories, card.sDocumentId);
	REQUIRE(events.size() == 2);
	REQUIRE(events.back().sEventId == "save-2");
	REQUIRE(events.back().eEventType == domain::E_EVENT_TYPE::Update);
	REQUIRE(events.back().eSource == domain::E_EVENT_SOURCE::Edit);
	REQUIRE(events.back().sDetailsJson == "{\"base_revision_id\":\"revision-1\",\"includes_paste\":false}");
	REQUIRE_FALSE(dt::StoredDraft(store.repositories, "draft-1"));
	const auto session = drafts->Session("draft-1");
	REQUIRE(session);
	REQUIRE_FALSE(session->bDirty);
}

// 대응 원본: tests/integration/test_save_coordinator.py::test_save_failure_preserves_committed_card_and_recovery_draft
TEST_CASE("PLAN-W6-0002 a failed save keeps the committed card and the recovery draft", "[w6][application][PLAN-W6-0002][WTL-CAP-PD-017][WTL-CAP-NC-021]")
{
	dt::Store store;
	const auto card = SaveCard(store);
	auto drafts = Drafts(store.drafts, "draft-failure");
	auto saver = Saver(store, *drafts, "failure");
	REQUIRE(drafts->OpenCard(card).Session);
	drafts->UpdateSession("draft-failure", Utf8(u8"실패시킬 본문"), 6);
	dt::Sql(store.database, u8"CREATE TRIGGER fail_card_update BEFORE UPDATE ON cards "
		u8"WHEN NEW.body = '실패시킬 본문' BEGIN SELECT RAISE(ABORT, '의도한 저장 실패'); END");

	const auto result = saver->Save("draft-failure");

	REQUIRE(result.eOutcome == app::E_SAVE_OUTCOME::Failed);
	REQUIRE(result.eError == app::E_SAVE_ERROR::RepositoryFailure);
	REQUIRE(store.database.LastError().find(Utf8(u8"의도한 저장 실패")) != std::string::npos);
	REQUIRE(dt::StoredCard(store.repositories, card.sId) == card);
	REQUIRE(dt::Revisions(store.repositories, card.sId).size() == 1);
	REQUIRE(dt::Events(store.repositories, card.sDocumentId).size() == 1);
	const auto stored = dt::StoredDraft(store.repositories, "draft-failure");
	REQUIRE(stored);
	REQUIRE(stored->sDraftText == Utf8(u8"실패시킬 본문"));
	const auto session = drafts->Session("draft-failure");
	REQUIRE(session);
	REQUIRE(session->bDirty);
}

// 대응 원본: tests/integration/test_save_coordinator.py::test_same_body_creates_no_revision_or_event_and_removes_draft
TEST_CASE("PLAN-W6-0003 an unchanged body creates no revision and removes the draft", "[w6][application][PLAN-W6-0003][WTL-CAP-TI-009][WTL-CAP-PD-018]")
{
	dt::Store store;
	const auto card = SaveCard(store);
	auto drafts = Drafts(store.drafts, "draft-same");
	auto saver = Saver(store, *drafts, "same");
	REQUIRE(drafts->OpenCard(card).Session);
	drafts->UpdateSession("draft-same", Utf8(u8"잠깐 변경"), 3);
	drafts->ProtectNow("draft-same");
	REQUIRE(dt::StoredDraft(store.repositories, "draft-same"));
	drafts->UpdateSession("draft-same", card.sBody, 0);

	const auto result = saver->Save("draft-same");

	REQUIRE(result.eOutcome == app::E_SAVE_OUTCOME::Unchanged);
	REQUIRE(dt::StoredCard(store.repositories, card.sId) == card);
	REQUIRE(dt::Revisions(store.repositories, card.sId).size() == 1);
	REQUIRE(dt::Events(store.repositories, card.sDocumentId).size() == 1);
	REQUIRE_FALSE(dt::StoredDraft(store.repositories, "draft-same"));
}

// 대응 원본: tests/integration/test_save_coordinator.py::test_base_revision_conflict_returns_comparison_and_stops_save
TEST_CASE("PLAN-W6-0004 a base revision conflict returns the comparison and stops", "[w6][application][PLAN-W6-0004]")
{
	dt::Store store;
	const auto card = SaveCard(store);
	auto first = Drafts(store.drafts, "draft-first");
	auto second = Drafts(store.drafts, "draft-second");
	REQUIRE(first->OpenCard(card).Session);
	REQUIRE(second->OpenCard(card).Session);
	first->UpdateSession("draft-first", Utf8(u8"오래된 편집"), 5);
	second->UpdateSession("draft-second", Utf8(u8"먼저 저장된 편집"), 5);
	REQUIRE(Saver(store, *second, "second-save")->Save("draft-second").eOutcome == app::E_SAVE_OUTCOME::Saved);

	const auto result = Saver(store, *first, "first-save")->Save("draft-first");

	REQUIRE(result.eOutcome == app::E_SAVE_OUTCOME::Conflict);
	REQUIRE(result.Conflict);
	REQUIRE(result.Conflict->sCardId == card.sId);
	REQUIRE(result.Conflict->sBaseRevisionId == card.sCurrentRevisionId);
	REQUIRE(result.Conflict->sCurrentRevisionId == std::optional<std::string>("second-save-1"));
	REQUIRE(result.Conflict->sBaseText == SavedBody());
	REQUIRE(result.Conflict->sCommittedText == Utf8(u8"먼저 저장된 편집"));
	REQUIRE(result.Conflict->sDraftText == Utf8(u8"오래된 편집"));
	REQUIRE(dt::Revisions(store.repositories, card.sId).size() == 2);
	const auto stale = dt::StoredDraft(store.repositories, "draft-first");
	REQUIRE(stale);
	REQUIRE(stale->sDraftText == Utf8(u8"오래된 편집"));
}

// 대응 원본: tests/integration/test_stabilization.py::test_real_database_lock_preserves_committed_card_and_emergency_draft
TEST_CASE("PLAN-W6-0005 a real database lock keeps the committed card and an emergency draft", "[w6][application][PLAN-W6-0005]")
{
	dt::Store store;
	Stabilization services(store.database, store.repositories);
	const auto document = dt::CreateDocument(store.repositories, "stabilization-document", Utf8(u8"안정화"), 1);
	const auto card = ServiceCard(services.cards, document.sId, Utf8(u8"확정 본문"));
	const auto directory = store.directory.Path() / "recovery";
	dt::VirtualTimers timers;
	dt::Options options;
	options.emergency = app::MakeFileDraftEmergencyWriter(directory);
	options.scheduler = timers.Sink();
	std::string message;
	options.failed = [&](const app::S_DRAFT_FAILED_EVENT& _Event) { message = _Event.sMessage; };
	auto drafts = Drafts(store.drafts, "locked-draft", options);
	REQUIRE(drafts->OpenCard(card).Session);
	drafts->UpdateSession("locked-draft", Utf8(u8"DB lock 중에도 잃지 않을 draft"), 4);

	// 잠금 대기 시간 자체는 계약이 아니므로 시험 연결만 0 으로 줄인다(원본은 5초를 기다린 뒤 실패한다).
	dt::Sql(store.database, u8"PRAGMA busy_timeout = 0");
	storage::C_DATABASE blocker;
	REQUIRE(blocker.Open(store.path().string()));
	REQUIRE(blocker.Execute("BEGIN IMMEDIATE"));

	const auto result = drafts->ProtectNow("locked-draft");

	REQUIRE(result.eOutcome == app::E_DRAFT_OUTCOME::StorageFailure);
	REQUIRE(message.find("locked") != std::string::npos);
	REQUIRE(blocker.Execute("ROLLBACK"));
	REQUIRE(dt::StoredCard(store.repositories, card.sId).sBody == Utf8(u8"확정 본문"));
	const auto emergency = directory / "locked-draft.json";
	REQUIRE(std::filesystem::is_regular_file(emergency));
	REQUIRE(dt::ReadFile(emergency).find(Utf8(u8"잃지 않을 draft")) != std::string::npos);

	// 원본 discard_session 은 타이머를 먼저 멈춘다 - 삭제가 잠겨 실패해도 버린 초안을 다시 쓰지 않는다.
	REQUIRE(drafts->ProtectNow("locked-draft").eOutcome == app::E_DRAFT_OUTCOME::Ok);
	drafts->UpdateSession("locked-draft", Utf8(u8"버릴 본문"), 1);
	REQUIRE(timers.IsActive("locked-draft"));
	REQUIRE(blocker.Execute("BEGIN IMMEDIATE"));
	std::vector<std::string> errors;
	drafts->SetLogSink([&](app::E_DRAFT_LOG_LEVEL _eLevel, const std::string& _sMessage) {
		if (_eLevel == app::E_DRAFT_LOG_LEVEL::Error) { errors.push_back(_sMessage); }
	});
	REQUIRE(drafts->DiscardSession("locked-draft").eOutcome == app::E_DRAFT_OUTCOME::StorageFailure);
	REQUIRE(errors == std::vector<std::string>{ Utf8(u8"recovery draft 삭제에 실패했습니다: locked-draft") });
	REQUIRE_FALSE(timers.IsActive("locked-draft"));
	REQUIRE(drafts->Session("locked-draft"));

	// 저장된 초안이 없는 세션은 쓰기 잠금 없이 해제된다.
	dt::Options emptyOptions;
	auto empty = Drafts(store.drafts, "locked-empty", emptyOptions);
	REQUIRE(empty->OpenNew(document.sId).Session);
	REQUIRE(empty->DiscardSession("locked-empty").eOutcome == app::E_DRAFT_OUTCOME::Ok);
	REQUIRE_FALSE(empty->Session("locked-empty"));
	REQUIRE(empty->DiscardSession("never-opened").eOutcome == app::E_DRAFT_OUTCOME::Ok);
	REQUIRE(blocker.Execute("ROLLBACK"));
}

// 대응 원본: tests/integration/test_stabilization.py::test_forced_process_exit_restores_committed_state_and_separate_draft
// 부모(PLAN-W6-0006)가 띄울 때만 일한다. 원본의 python -c 자식 자리이며 소멸자 없이 끝난다.
TEST_CASE("draft forced exit child process", "[.][draft-forced-exit-child]")
{
	wchar_t path[32768]{};
	const DWORD length = ::GetEnvironmentVariableW(L"PYNOTE_FORCE_EXIT_DB", path, 32768);
	if (length == 0 || length >= 32768) {
		SUCCEED("부모 시험이 띄울 때만 동작한다");
		return;
	}
	storage::C_DATABASE database;
	dt::OpenDatabase(database, std::filesystem::path(path));
	storage::C_REPOSITORIES repositories(database);
	app::C_REPOSITORY_DRAFT_STORE store(database, repositories);
	Stabilization services(database, repositories);
	const auto document = dt::CreateDocument(repositories, "forced-document", Utf8(u8"강제 종료"), 1);
	const auto card = ServiceCard(services.cards, document.sId, Utf8(u8"강제 종료 전 확정본"));
	auto drafts = Drafts(store, "forced-draft");
	REQUIRE(drafts->OpenCard(card).Session);
	drafts->UpdateSession("forced-draft", Utf8(u8"강제 종료 시 복구할 draft"), 3);
	REQUIRE(drafts->ProtectNow("forced-draft").eOutcome == app::E_DRAFT_OUTCOME::Ok);
	::TerminateProcess(::GetCurrentProcess(), 17);
}

// 대응 원본: tests/integration/test_stabilization.py::test_forced_process_exit_restores_committed_state_and_separate_draft
TEST_CASE("PLAN-W6-0006 forced process exit restores committed state and a separate draft", "[w6][application][PLAN-W6-0006]")
{
	dt::TempDirectory directory;
	const auto databasePath = directory.Path() / "forced.db";
	wchar_t executable[32768]{};
	REQUIRE(::GetModuleFileNameW(nullptr, executable, static_cast<DWORD>(std::size(executable))) != 0);
	const std::string childName = FORCE_EXIT_CHILD;
	std::wstring command = L"\"" + std::wstring(executable) + L"\" \""
		+ std::wstring(childName.begin(), childName.end()) + L"\"";
	REQUIRE(::SetEnvironmentVariableW(L"PYNOTE_FORCE_EXIT_DB", databasePath.c_str()));

	STARTUPINFOW startup{};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process{};
	const BOOL created = ::CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE,
		CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
	::SetEnvironmentVariableW(L"PYNOTE_FORCE_EXIT_DB", nullptr);
	REQUIRE(created);
	const DWORD waited = ::WaitForSingleObject(process.hProcess, 60000);
	if (waited != WAIT_OBJECT_0) {
		::TerminateProcess(process.hProcess, 1);
		::WaitForSingleObject(process.hProcess, 5000);
	}
	DWORD exitCode = 0;
	::GetExitCodeProcess(process.hProcess, &exitCode);
	::CloseHandle(process.hThread);
	::CloseHandle(process.hProcess);
	REQUIRE(waited == WAIT_OBJECT_0);
	REQUIRE(exitCode == 17);

	storage::C_DATABASE restarted;
	REQUIRE(restarted.Open(databasePath.string()));
	storage::C_REPOSITORIES repositories(restarted);
	std::vector<domain::S_CARD> cards;
	std::vector<domain::S_DRAFT> drafts;
	REQUIRE(repositories.ListCards("forced-document", &cards) == storage::E_REPO_RESULT::Ok);
	REQUIRE(repositories.ListDrafts("forced-document", &drafts) == storage::E_REPO_RESULT::Ok);
	REQUIRE(cards.size() == 1);
	REQUIRE(cards[0].sBody == Utf8(u8"강제 종료 전 확정본"));
	REQUIRE(drafts.size() == 1);
	REQUIRE(drafts[0].sDraftText == Utf8(u8"강제 종료 시 복구할 draft"));
}

// 대응 원본: tests/integration/test_stabilization.py::test_repeated_paste_save_and_cancel_keeps_revision_boundaries_atomic
TEST_CASE("PLAN-W6-0007 repeated paste save and cancel keep revision boundaries", "[w6][application][PLAN-W6-0007]")
{
	dt::Store store;
	Stabilization services(store.database, store.repositories);
	const auto document = dt::CreateDocument(store.repositories, "stabilization-document", Utf8(u8"안정화"), 1);
	auto card = ServiceCard(services.cards, document.sId, Utf8(u8"초기"));
	auto drafts = dt::MakeCoordinator(store.drafts);
	auto saver = Saver(store, *drafts, "save");

	for (int number = 0; number < 20; ++number) {
		const auto opened = drafts->OpenCard(card);
		REQUIRE(opened.Session);
		drafts->UpdateSession(opened.Session->sDraftId,
			Utf8(u8"붙여넣기 저장 ") + std::to_string(number) + Utf8(u8" \U0001F600"), 0, true);
		const auto result = saver->Save(opened.Session->sDraftId);
		REQUIRE(result.eOutcome == app::E_SAVE_OUTCOME::Saved);
		card = *result.Card;

		const auto cancelled = drafts->OpenCard(card);
		REQUIRE(cancelled.Session);
		drafts->UpdateSession(cancelled.Session->sDraftId, Utf8(u8"취소할 본문 ") + std::to_string(number), 0);
		REQUIRE(drafts->DiscardSession(cancelled.Session->sDraftId).eOutcome == app::E_DRAFT_OUTCOME::Ok);
		REQUIRE(dt::StoredCard(store.repositories, card.sId) == card);
	}

	REQUIRE(dt::Revisions(store.repositories, card.sId).size() == 21);
	const auto events = dt::Events(store.repositories, document.sId);
	REQUIRE(events.size() == 21);
	REQUIRE(events.back().sDetailsJson.find("\"includes_paste\":true") != std::string::npos);
	REQUIRE(dt::QueryRowCount(store.database, "PRAGMA foreign_key_check") == 0);
}

// 대응 원본: tests/integration/test_stabilization.py::test_every_non_purge_destructive_path_has_a_recovery_state
TEST_CASE("PLAN-W6-0008 every non purge destructive path keeps a recovery state", "[w6][application][PLAN-W6-0008]")
{
	dt::Store store;
	Stabilization services(store.database, store.repositories);
	const auto document = dt::CreateDocument(store.repositories, "stabilization-document", Utf8(u8"안정화"), 1);
	auto original = ServiceCard(services.cards, document.sId, Utf8(u8"첫 문단\n\n둘째 문단"));

	domain::S_CARD trashed;
	REQUIRE(services.cards.SoftDelete(original.sId, std::nullopt, false, std::nullopt, &trashed)
		== app::E_CARD_SERVICE_RESULT::Ok);
	REQUIRE(trashed.nDeletedAtUs);
	REQUIRE(services.cards.RestoreCard(original.sId, &original) == app::E_CARD_SERVICE_RESULT::Ok);
	REQUIRE_FALSE(original.nDeletedAtUs);

	app::C_HISTORY_SERVICE history(store.database, store.repositories,
		[now = std::make_shared<std::int64_t>(5000000)] { return ++*now; }, dt::Ids("history"));
	auto current = dt::StoredCard(store.repositories, original.sId);
	auto drafts = dt::MakeCoordinator(store.drafts);
	const auto opened = drafts->OpenCard(current);
	REQUIRE(opened.Session);
	drafts->UpdateSession(opened.Session->sDraftId, current.sBody + Utf8(u8" 수정"), 0);
	const auto saved = Saver(store, *drafts, "save")->Save(opened.Session->sDraftId);
	REQUIRE(saved.eOutcome == app::E_SAVE_OUTCOME::Saved);
	current = *saved.Card;
	const auto before = dt::Revisions(store.repositories, current.sId);

	app::S_RESTORE_RESULT restored;
	REQUIRE(history.Restore(current.sId, before.front().sId, &restored) == app::E_HISTORY_RESULT::Ok);

	REQUIRE(restored.Revision.sParentRevisionId == current.sCurrentRevisionId);
	REQUIRE(dt::Revisions(store.repositories, current.sId).size() == before.size() + 1);
	REQUIRE(dt::QueryRowCount(store.database, "PRAGMA foreign_key_check") == 0);
}
