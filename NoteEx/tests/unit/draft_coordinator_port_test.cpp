#include "draft_port_test_support.h"

#include <algorithm>
#include <functional>
#include <stdexcept>

#pragma comment(lib, "NoteExCore")

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	namespace dt = draft_port_test;
	using dt::Utf8;

	std::string Title() { return Utf8(u8"초안 테스트"); }

	std::string Committed(int _nNumber) { return Utf8(u8"확정 본문 ") + std::to_string(_nNumber); }

	domain::S_CARD Card(dt::Store& _Store, int _nNumber = 1)
	{
		return dt::CreateCard(_Store.repositories, _nNumber, Committed(_nNumber), Title());
	}

	app::S_DRAFT_RECOVERY_CANDIDATE Candidate(const std::string& _sDocumentId,
		const std::optional<std::string>& _sCardId, const std::string& _sDraftId)
	{
		app::S_DRAFT_RECOVERY_CANDIDATE candidate;
		candidate.Draft = dt::MakeDraft(_sDraftId, _sDocumentId, _sCardId, std::nullopt,
			"draft text " + _sDraftId, 2, 10);
		candidate.sCommittedText = "committed";
		return candidate;
	}

	bool Contains(const std::vector<dt::LogLine>& _Lines, const std::string& _sPart,
		app::E_DRAFT_LOG_LEVEL _eLevel)
	{
		return std::any_of(_Lines.begin(), _Lines.end(), [&](const dt::LogLine& _Line) {
			return _Line.level == _eLevel && _Line.message.find(_sPart) != std::string::npos;
		});
	}

	app::DraftLogSink Collect(std::vector<dt::LogLine>& _Lines)
	{
		return [&_Lines](app::E_DRAFT_LOG_LEVEL _eLevel, const std::string& _sMessage) {
			_Lines.push_back({ _eLevel, _sMessage });
		};
	}

	void CheckTimestampRelation(std::int64_t _nDraftUpdatedAtUs, bool _bCommittedIsNewer)
	{
		dt::Store store;
		const auto card = Card(store);
		const auto text = Utf8(u8"시각과 무관하게 처분할 초안");
		REQUIRE(store.repositories.CreateDraft(dt::MakeDraft("draft-time-relation", card.sDocumentId, card.sId,
			card.sCurrentRevisionId, text, 4, _nDraftUpdatedAtUs)) == storage::E_REPO_RESULT::Ok);

		const auto result = dt::MakeCoordinator(store.drafts)->RecoveryCandidates();

		REQUIRE(result.eOutcome == app::E_DRAFT_OUTCOME::Ok);
		REQUIRE(result.Candidates.size() == 1);
		REQUIRE(result.Candidates[0].Draft.sId == "draft-time-relation");
		REQUIRE(result.Candidates[0].sCommittedText == card.sBody);
		REQUIRE(result.Candidates[0].sCommittedRevisionId == card.sCurrentRevisionId);
		REQUIRE(result.Candidates[0].bCommittedIsNewer == _bCommittedIsNewer);
	}

	// 저장 호출 사이에 끼어드는 원본 _ReentrantRepositories 의 자리다.
	class ReentrantStore final : public app::I_DRAFT_STORE
	{
	public:
		explicit ReentrantStore(app::I_DRAFT_STORE& _Inner) : inner_(_Inner) {}

		storage::E_REPO_RESULT ListDocuments(std::vector<domain::S_DOCUMENT>* _pOut) override
			{ return inner_.ListDocuments(_pOut); }
		storage::E_REPO_RESULT GetDocument(const std::string& _sId, domain::S_DOCUMENT* _pOut) override
			{ return inner_.GetDocument(_sId, _pOut); }
		storage::E_REPO_RESULT ListDrafts(const std::string& _sId, std::vector<domain::S_DRAFT>* _pOut) override
			{ return inner_.ListDrafts(_sId, _pOut); }
		storage::E_REPO_RESULT GetDraft(const std::string& _sId, domain::S_DRAFT* _pOut) override
			{ return inner_.GetDraft(_sId, _pOut); }
		storage::E_REPO_RESULT GetCard(const std::string& _sId, domain::S_CARD* _pOut) override
			{ return inner_.GetCard(_sId, _pOut); }
		storage::E_REPO_RESULT GetRevision(const std::string& _sId, domain::S_CARD_REVISION* _pOut) override
			{ return inner_.GetRevision(_sId, _pOut); }
		storage::E_REPO_RESULT UpsertDraft(const domain::S_DRAFT& _Draft) override
		{
			const auto result = inner_.UpsertDraft(_Draft);
			++writes;
			if (result == storage::E_REPO_RESULT::Ok && onWrite) { onWrite(); }
			return result;
		}
		storage::E_REPO_RESULT DeleteDraft(const std::string& _sId) override { return inner_.DeleteDraft(_sId); }

		std::function<void()> onWrite;
		int writes{ 0 };

	private:
		app::I_DRAFT_STORE& inner_;
	};

	// 실제 Win32 파일 연산 위에 쓰기 실패만 끼워 넣는다. 실패 전에 절반을 써서 디스크가 가득 찬
	// 모양을 만든다.
	class FaultyFiles final : public app::I_BINDING_FILE_SYSTEM
	{
	public:
		bool ReadAllBytes(const std::string& _sPath, std::vector<std::uint8_t>* _pBytes,
			bool* _pFound) const override { return inner_.ReadAllBytes(_sPath, _pBytes, _pFound); }
		bool Stat(const std::string& _sPath, std::int64_t* _pnSize, std::int64_t* _pnMtimeNs) const override
			{ return inner_.Stat(_sPath, _pnSize, _pnMtimeNs); }
		bool CreateUniqueTemporaryPathFor(const std::string& _sTargetPath, std::string* _psPath) override
			{ return inner_.CreateUniqueTemporaryPathFor(_sTargetPath, _psPath); }
		bool WriteAllBytes(const std::string& _sPath, std::span<const std::uint8_t> _Bytes) override
		{
			if (!failWrite) { return inner_.WriteAllBytes(_sPath, _Bytes); }
			(void)inner_.WriteAllBytes(_sPath, _Bytes.first(_Bytes.size() / 2));
			return false;
		}
		bool Replace(const std::string& _sFrom, const std::string& _sTo) override
			{ return inner_.Replace(_sFrom, _sTo); }
		bool Remove(const std::string& _sPath) override { return inner_.Remove(_sPath); }
		const std::string& LastError() const override { return inner_.LastError(); }

		bool failWrite{ false };

	private:
		pynote::platform::C_WIN32_BINDING_FILE_SYSTEM inner_;
	};

	std::vector<std::string> FileNames(const std::filesystem::path& _Directory)
	{
		std::vector<std::string> names;
		for (const auto& entry : std::filesystem::directory_iterator(_Directory)) {
			names.push_back(entry.path().filename().string());
		}
		return names;
	}
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_build_recovery_plans_preserves_order_and_opened_nonfirst_candidate
TEST_CASE("PLAN-W6-0144 recovery plans keep candidate order and prefer the opened card", "[w6][application][PLAN-W6-0144][WTL-CAP-NC-019]")
{
	const std::vector<app::S_DRAFT_RECOVERY_CANDIDATE> candidates{
		Candidate("document-b", "card-b1", "draft-b1"), Candidate("document-a", "card-a1", "draft-a1"),
		Candidate("document-b", "card-b2", "draft-b2"), Candidate("document-b", "card-b1", "draft-b1-copy"),
		Candidate("document-a", std::nullopt, "draft-new"), Candidate("document-a", "card-a2", "draft-a2") };

	const auto plans = app::C_DRAFT_COORDINATOR::BuildRecoveryPlans(candidates,
		{ { "document-b", "card-b2" }, { "document-a", "not-a-candidate" } });

	REQUIRE(plans == std::vector<app::S_DOCUMENT_RECOVERY_PLAN>{
		{ "document-b", "card-b2", { "card-b1" } }, { "document-a", "card-a1", { "card-a2" } } });

	// 열린 카드가 없으면(None) 첫 후보를 보이고, new 초안만 있는 문서는 계획이 없다.
	const auto unopened = app::C_DRAFT_COORDINATOR::BuildRecoveryPlans(candidates, { { "document-b", std::nullopt } });
	REQUIRE(unopened.size() == 2);
	REQUIRE(unopened[0].sDisplayCardId == "card-b1");
	REQUIRE(unopened[0].DeferredCardIds == std::vector<std::string>{ "card-b2" });
	REQUIRE(app::C_DRAFT_COORDINATOR::BuildRecoveryPlans(
		{ Candidate("document-a", std::nullopt, "draft-new") }, {}).empty());
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_recovery_candidates_keep_all_timestamp_relations[2002-False]
TEST_CASE("PLAN-W6-0145 recovery candidate newer than the revision is not stale", "[w6][application][PLAN-W6-0145]")
{
	CheckTimestampRelation(2002, false);
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_recovery_candidates_keep_all_timestamp_relations[2001-True]
TEST_CASE("PLAN-W6-0146 recovery candidate written at the revision time counts as older", "[w6][application][PLAN-W6-0146]")
{
	CheckTimestampRelation(2001, true);
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_recovery_candidates_keep_all_timestamp_relations[2000-True]
TEST_CASE("PLAN-W6-0147 recovery candidate older than the revision stays listed", "[w6][application][PLAN-W6-0147]")
{
	CheckTimestampRelation(2000, true);
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_recovery_candidates_cover_revisionless_and_exclude_new_draft
TEST_CASE("PLAN-W6-0148 recovery candidates include revisionless cards and skip new drafts", "[w6][application][PLAN-W6-0148]")
{
	dt::Store store;
	const auto card = Card(store);
	dt::Sql(store.database, u8"UPDATE cards SET current_revision_id = NULL WHERE id = 'card-1'");
	REQUIRE(store.repositories.CreateDraft(dt::MakeDraft("draft-revisionless", card.sDocumentId, card.sId,
		std::nullopt, Utf8(u8"리비전 없는 카드 초안"), 3, 1)) == storage::E_REPO_RESULT::Ok);
	REQUIRE(store.repositories.CreateDraft(dt::MakeDraft("draft-new-card", card.sDocumentId, std::nullopt,
		std::nullopt, Utf8(u8"새 카드 입력기 초안"), 2, 2)) == storage::E_REPO_RESULT::Ok);
	const auto before = dt::StoredDraft(store.repositories, "draft-new-card");

	const auto result = dt::MakeCoordinator(store.drafts)->RecoveryCandidates();

	const auto after = dt::StoredDraft(store.repositories, "draft-new-card");
	REQUIRE(result.Candidates.size() == 1);
	REQUIRE(result.Candidates[0].Draft.sId == "draft-revisionless");
	REQUIRE_FALSE(result.Candidates[0].bCommittedIsNewer);
	REQUIRE(before.has_value());
	REQUIRE((after.has_value() && *after == *before));

	// new 초안이 여럿이면 원본 max(updated_at_us, id)를 복원하고 복원·중복을 기록한다.
	REQUIRE(store.repositories.CreateDraft(dt::MakeDraft("draft-new-later", card.sDocumentId, std::nullopt,
		std::nullopt, "later", 1, 3)) == storage::E_REPO_RESULT::Ok);
	REQUIRE(store.repositories.CreateDraft(dt::MakeDraft("draft-new-tie", card.sDocumentId, std::nullopt,
		std::nullopt, "tie", 1, 3)) == storage::E_REPO_RESULT::Ok);
	std::vector<dt::LogLine> lines;
	auto editor = dt::MakeCoordinator(store.drafts);
	editor->SetLogSink(Collect(lines));
	const auto opened = editor->OpenNew(card.sDocumentId);
	REQUIRE(opened.Session);
	REQUIRE(opened.Session->sDraftId == "draft-new-tie");
	REQUIRE(opened.Session->sText == "tie");
	REQUIRE(opened.Session->bDirty);
	REQUIRE(Contains(lines, Utf8(u8"new recovery draft를 복원했습니다"), app::E_DRAFT_LOG_LEVEL::Info));
	REQUIRE(Contains(lines, "count=3", app::E_DRAFT_LOG_LEVEL::Warning));
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_idle_recovery_waits_for_ime_commit
TEST_CASE("PLAN-W6-0149 idle protection waits for the IME composition to end", "[w6][application][PLAN-W6-0149]")
{
	dt::Store store;
	const auto card = Card(store);
	dt::VirtualTimers timers;
	dt::Options options;
	options.idleMs = 10;
	options.wall = [] { return std::int64_t{ 5000 }; };
	options.ids = dt::FixedId("draft-ime");
	options.scheduler = timers.Sink();
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	REQUIRE(coordinator->OpenCard(card).Session);
	const auto jamo = Utf8(u8"ㅎ");

	// 조합을 한 적이 없는 세션의 해제는 타이머를 걸지 않는다.
	coordinator->SetImeComposing("draft-ime", false);
	REQUIRE(timers.commands.empty());

	coordinator->UpdateSession("draft-ime", jamo, 1);
	coordinator->SetImeComposing("draft-ime", true);
	REQUIRE(coordinator->IsImeComposing("draft-ime"));
	REQUIRE_FALSE(timers.IsActive("draft-ime"));
	timers.Advance(*coordinator, 30);
	REQUIRE_FALSE(dt::StoredDraft(store.repositories, "draft-ime"));

	// 조합 중 입력과 즉시 보호 요청도 저장하지 않는다.
	coordinator->UpdateSession("draft-ime", jamo, 1);
	REQUIRE(coordinator->ProtectNow("draft-ime").eOutcome == app::E_DRAFT_OUTCOME::NoOp);
	timers.Advance(*coordinator, 30);
	REQUIRE_FALSE(dt::StoredDraft(store.repositories, "draft-ime"));

	coordinator->SetImeComposing("draft-ime", false);
	REQUIRE_FALSE(coordinator->IsImeComposing("draft-ime"));
	timers.Advance(*coordinator, 10);
	const auto stored = dt::StoredDraft(store.repositories, "draft-ime");
	REQUIRE(stored);
	REQUIRE(stored->sDraftText == jamo);
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_continuous_updates_force_draft_protection_at_max_age
TEST_CASE("PLAN-W6-0150 continuous input is protected at the maximum age", "[w6][application][PLAN-W6-0150][WTL-CAP-FI-086][WTL-CAP-PL-020][WTL-CAP-NC-017]")
{
	dt::Store store;
	const auto card = Card(store);
	dt::VirtualTimers timers;
	std::int64_t wall = 500000;
	std::int64_t age = 0;
	dt::Options options;
	options.wall = [&] { return wall; };
	options.age = [&] { return age; };
	options.ids = dt::FixedId("draft-max-age");
	options.scheduler = timers.Sink();
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	coordinator->SetIdleMs(100);
	REQUIRE(coordinator->OpenCard(card).Session);
	const auto revisions = dt::Revisions(store.repositories, card.sId).size();
	const std::string base = Utf8(u8"연속 입력 ");

	for (const auto& [at, suffix] : std::vector<std::pair<std::int64_t, std::string>>{
		{ 0, "1" }, { 40000, "12" }, { 80000, "123" } }) {
		wall = 500000 - at;
		age = at;
		const auto text = base + suffix;
		coordinator->UpdateSession("draft-max-age", text, static_cast<std::int64_t>(text.size()));
		REQUIRE_FALSE(dt::StoredDraft(store.repositories, "draft-max-age"));
	}

	wall = 380000;
	age = 120000;
	coordinator->UpdateSession("draft-max-age", base + "1234", 10);

	const auto stored = dt::StoredDraft(store.repositories, "draft-max-age");
	REQUIRE(stored);
	REQUIRE(stored->sDraftText == base + "1234");
	REQUIRE(stored->nUpdatedAtUs == 380000);
	REQUIRE(dt::Revisions(store.repositories, card.sId).size() == revisions);

	// 원본 set_idle_ms: 도는 타이머는 새 간격으로 다시 시작하고, 음수는 거절한다.
	REQUIRE(timers.IsActive("draft-max-age"));
	coordinator->SetIdleMs(500);
	REQUIRE(timers.commands.back().eAction == app::E_DRAFT_SCHEDULER_ACTION::Arm);
	REQUIRE(timers.commands.back().nDelayMs == 500);
	REQUIRE_THROWS_AS(coordinator->SetIdleMs(-1), std::invalid_argument);
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_first_dirty_input_anchors_age_after_long_clean_session
TEST_CASE("PLAN-W6-0151 the first dirty input anchors the protection age", "[w6][application][PLAN-W6-0151]")
{
	dt::Store store;
	const auto card = Card(store);
	std::int64_t age = 0;
	dt::Options options;
	options.idleMs = 100;
	options.wall = [] { return std::int64_t{ 7000 }; };
	options.age = [&] { return age; };
	options.ids = dt::FixedId("draft-first-dirty-anchor");
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	REQUIRE(coordinator->OpenCard(card).Session);

	age = 10000000;
	coordinator->UpdateSession("draft-first-dirty-anchor", Utf8(u8"오래 열린 뒤 첫 입력"), 11);

	REQUIRE_FALSE(dt::StoredDraft(store.repositories, "draft-first-dirty-anchor"));
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_dirty_clean_dirty_resets_max_age_interval
TEST_CASE("PLAN-W6-0152 returning to the committed text restarts the age interval", "[w6][application][PLAN-W6-0152]")
{
	dt::Store store;
	const auto card = Card(store);
	dt::VirtualTimers timers;
	std::int64_t age = 0;
	dt::Options options;
	options.idleMs = 100;
	options.wall = [] { return std::int64_t{ 8000 }; };
	options.age = [&] { return age; };
	options.ids = dt::FixedId("draft-dirty-reset");
	options.scheduler = timers.Sink();
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	REQUIRE(coordinator->OpenCard(card).Session);
	const std::string id = "draft-dirty-reset";

	coordinator->UpdateSession(id, Utf8(u8"첫 dirty 구간"), 8);
	age = 90000;
	const auto clean = coordinator->UpdateSession(id, card.sBody, 4);
	REQUIRE(clean.Session);
	REQUIRE_FALSE(clean.Session->bDirty);
	REQUIRE_FALSE(timers.IsActive(id));

	age = 1000000;
	coordinator->UpdateSession(id, Utf8(u8"둘째 dirty 구간"), 9);
	age = 1099999;
	coordinator->UpdateSession(id, Utf8(u8"둘째 dirty 구간 2"), 11);
	REQUIRE_FALSE(dt::StoredDraft(store.repositories, id));

	age = 1100000;
	coordinator->UpdateSession(id, Utf8(u8"둘째 dirty 구간 3"), 11);

	const auto stored = dt::StoredDraft(store.repositories, id);
	REQUIRE(stored);
	REQUIRE(stored->sDraftText == Utf8(u8"둘째 dirty 구간 3"));
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_duplicate_protection_writes_once_and_rewrites_after_discard
TEST_CASE("PLAN-W6-0153 duplicate protection writes once and rewrites after discard", "[w6][application][PLAN-W6-0153]")
{
	dt::Store store;
	const auto card = Card(store);
	dt::VirtualTimers timers;
	std::vector<std::string> protectedIds;
	dt::Options options;
	options.idleMs = 10;
	options.wall = [] { return std::int64_t{ 5000 }; };
	options.ids = dt::FixedId("draft-deduplicated");
	options.scheduler = timers.Sink();
	options.protectedSink = [&](const app::S_DRAFT_PROTECTED_EVENT& _Event) { protectedIds.push_back(_Event.sDraftId); };
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	REQUIRE(coordinator->OpenCard(card).Session);
	const std::string id = "draft-deduplicated";
	const auto revisions = dt::Revisions(store.repositories, card.sId).size();
	const auto text = Utf8(u8"한 번만 기록할 본문");
	coordinator->UpdateSession(id, text, 5);

	coordinator->ProtectNow(id);
	coordinator->ProtectNow(id);
	coordinator->ProtectNow(id);
	timers.Advance(*coordinator, 10);

	REQUIRE(timers.fired == 1);
	REQUIRE(protectedIds == std::vector<std::string>{ id });
	REQUIRE(coordinator->DiscardDraft(id).eOutcome == app::E_DRAFT_OUTCOME::Ok);
	REQUIRE_FALSE(dt::StoredDraft(store.repositories, id));

	coordinator->ProtectNow(id);

	const auto stored = dt::StoredDraft(store.repositories, id);
	REQUIRE(stored);
	REQUIRE(stored->sDraftText == text);
	REQUIRE(protectedIds == std::vector<std::string>{ id, id });
	REQUIRE(dt::Revisions(store.repositories, card.sId).size() == revisions);

	// 원본 discard_draft 는 행이 이미 없어도 중복 기록 키를 버린다 - 다시 보호하면 다시 쓴다.
	REQUIRE(store.drafts.DeleteDraft(id) == storage::E_REPO_RESULT::Ok);
	REQUIRE(coordinator->DiscardDraft(id).eOutcome == app::E_DRAFT_OUTCOME::NotFound);
	coordinator->ProtectNow(id);
	REQUIRE(dt::StoredDraft(store.repositories, id));
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_single_protection_hashes_body_once
TEST_CASE("PLAN-W6-0154 one protection hashes the body once", "[w6][application][PLAN-W6-0154]")
{
	dt::Store store;
	const auto card = Card(store);
	std::vector<std::string> hashCalls;
	dt::Options options;
	options.ids = dt::FixedId("draft-single-hash");
	options.hash = [&](const std::string& _sText) { hashCalls.push_back(_sText); return storage::TextHash(_sText); };
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	REQUIRE(coordinator->OpenCard(card).Session);
	const auto text = Utf8(u8"한 번만 해시할 본문");
	coordinator->UpdateSession("draft-single-hash", text, 10);
	hashCalls.clear();

	coordinator->ProtectNow("draft-single-hash");

	REQUIRE(hashCalls == std::vector<std::string>{ text });
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_save_coordinator_invalidates_deduplication_after_unchanged_save
TEST_CASE("PLAN-W6-0155 an unchanged save invalidates the duplicate write key", "[w6][application][PLAN-W6-0155]")
{
	dt::Store store;
	const auto card = Card(store);
	dt::Options options;
	options.wall = [] { return std::int64_t{ 5000 }; };
	options.age = [] { return std::int64_t{ 6000 }; };
	options.ids = dt::FixedId("draft-save-invalidation");
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	REQUIRE(coordinator->OpenCard(card).Session);
	const std::string id = "draft-save-invalidation";
	const auto text = Utf8(u8"저장 전에 보호한 본문");
	coordinator->UpdateSession(id, text, 10);
	coordinator->ProtectNow(id);
	coordinator->UpdateSession(id, card.sBody, static_cast<std::int64_t>(card.sBody.size()));
	app::C_SAVE_COORDINATOR saver(store.database, store.repositories, *coordinator,
		[] { return std::int64_t{ 7000 }; }, dt::Ids("save"));

	const auto result = saver.Save(id);

	REQUIRE(result.eOutcome == app::E_SAVE_OUTCOME::Unchanged);
	REQUIRE_FALSE(dt::StoredDraft(store.repositories, id));
	coordinator->UpdateSession(id, text, 10);
	coordinator->ProtectNow(id);
	const auto stored = dt::StoredDraft(store.repositories, id);
	REQUIRE(stored);
	REQUIRE(stored->sDraftText == text);
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_release_session_invalidates_deduplication_for_reused_id
TEST_CASE("PLAN-W6-0156 releasing a session forgets its duplicate write key", "[w6][application][PLAN-W6-0156]")
{
	dt::Store store;
	const auto card = Card(store);
	dt::VirtualTimers timers;
	int writes = 0;
	dt::Options options;
	options.wall = [] { return std::int64_t{ 5000 }; };
	options.age = [] { return std::int64_t{ 6000 }; };
	options.ids = dt::FixedId("draft-released-id");
	options.scheduler = timers.Sink();
	options.protectedSink = [&](const app::S_DRAFT_PROTECTED_EVENT&) { ++writes; };
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	const std::string id = "draft-released-id";
	const auto text = Utf8(u8"해제 전에 보호한 본문");
	REQUIRE(coordinator->OpenCard(card).Session);
	coordinator->UpdateSession(id, text, 10);
	coordinator->ProtectNow(id);

	REQUIRE(coordinator->ReleaseSession(id).eOutcome == app::E_DRAFT_OUTCOME::Ok);
	REQUIRE_FALSE(timers.IsActive(id));
	REQUIRE(store.drafts.DeleteDraft(id) == storage::E_REPO_RESULT::Ok);
	const auto reopened = coordinator->OpenCard(card);
	REQUIRE(reopened.Session);
	REQUIRE(reopened.Session->sDraftId == id);
	coordinator->UpdateSession(id, text, 10);
	coordinator->ProtectNow(id);

	const auto stored = dt::StoredDraft(store.repositories, id);
	REQUIRE(stored);
	REQUIRE(stored->sDraftText == text);
	REQUIRE(writes == 2);

	// 해제 없이 같은 초안을 다시 열면 원본처럼 붙여넣기 여부·유휴 타이머·중복 기록 키가 남는다.
	coordinator->UpdateSession(id, text, 10, true);
	const auto recovered = coordinator->OpenCard(card, app::E_DRAFT_DISPOSITION::Recover);
	REQUIRE(recovered.Session);
	REQUIRE(coordinator->IncludesPaste(id));
	REQUIRE(timers.IsActive(id));
	coordinator->ProtectNow(id);
	REQUIRE(writes == 2);
	const auto resolved = coordinator->ResolveCandidate(id, app::E_DRAFT_DISPOSITION::Recover);
	REQUIRE(resolved.Session);
	REQUIRE(coordinator->IncludesPaste(id));
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_max_age_write_failure_is_swallowed_and_next_input_retries
TEST_CASE("PLAN-W6-0157 a failed maximum age write is swallowed and retried", "[w6][application][PLAN-W6-0157]")
{
	dt::Store store;
	const auto card = Card(store);
	std::int64_t now = 0;
	std::vector<std::string> failedIds;
	std::vector<std::string> messages;
	dt::Options options;
	options.idleMs = 100;
	options.wall = [] { return std::int64_t{ 5000 }; };
	options.age = [&] { return now; };
	options.ids = dt::FixedId("draft-max-age-retry");
	options.failed = [&](const app::S_DRAFT_FAILED_EVENT& _Event) {
		failedIds.push_back(_Event.sDraftId);
		messages.push_back(_Event.sMessage);
	};
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	const std::string id = "draft-max-age-retry";
	REQUIRE(coordinator->OpenCard(card).Session);
	coordinator->UpdateSession(id, Utf8(u8"실패 전 본문"), 6);
	dt::Sql(store.database, u8"CREATE TRIGGER fail_max_age_draft_insert BEFORE INSERT ON drafts "
		u8"BEGIN SELECT RAISE(ABORT, '의도한 max age 실패'); END");

	now = 100000;
	const auto failed = coordinator->UpdateSession(id, Utf8(u8"첫 보호 실패 본문"), 8);

	REQUIRE(failed.eOutcome == app::E_DRAFT_OUTCOME::Ok);
	REQUIRE(failedIds == std::vector<std::string>{ id });
	REQUIRE(messages.front().find(Utf8(u8"의도한 max age 실패")) != std::string::npos);
	REQUIRE_FALSE(dt::StoredDraft(store.repositories, id));
	dt::Sql(store.database, u8"DROP TRIGGER fail_max_age_draft_insert");
	now = 110000;
	coordinator->UpdateSession(id, Utf8(u8"다음 입력 재시도 본문"), 9);

	const auto stored = dt::StoredDraft(store.repositories, id);
	REQUIRE(stored);
	REQUIRE(stored->sDraftText == Utf8(u8"다음 입력 재시도 본문"));
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_restart_recovery_supports_recover_discard_and_later
TEST_CASE("PLAN-W6-0158 restart recovery supports recover discard and later", "[w6][application][PLAN-W6-0158]")
{
	dt::TempDirectory directory;
	const auto path = directory.Path() / "pynote.db";
	std::vector<domain::S_CARD> cards;
	{
		storage::C_DATABASE database;
		dt::OpenDatabase(database, path);
		storage::C_REPOSITORIES repositories(database);
		app::C_REPOSITORY_DRAFT_STORE drafts(database, repositories);
		for (int number = 1; number <= 3; ++number) {
			cards.push_back(dt::CreateCard(repositories, number, Committed(number), Title()));
		}
		const std::vector<std::string> ids{ "draft-recover", "draft-discard", "draft-later" };
		std::size_t next = 0;
		dt::Options options;
		options.wall = [] { return std::int64_t{ 9000 }; };
		options.ids = [&] { return ids[next++]; };
		auto first = dt::MakeCoordinator(drafts, options);
		for (const auto& card : cards) {
			const auto opened = first->OpenCard(card);
			REQUIRE(opened.Session);
			first->UpdateSession(opened.Session->sDraftId, card.sBody + Utf8(u8" + 미저장"), 4);
			REQUIRE(first->ProtectNow(opened.Session->sDraftId).eOutcome == app::E_DRAFT_OUTCOME::Ok);
		}
	}

	storage::C_DATABASE restartedDatabase;
	REQUIRE(restartedDatabase.Open(path.string()));
	storage::C_REPOSITORIES repositories(restartedDatabase);
	app::C_REPOSITORY_DRAFT_STORE drafts(restartedDatabase, repositories);
	auto restarted = dt::MakeCoordinator(drafts);
	const auto candidates = restarted->RecoveryCandidates();
	std::vector<std::string> ids;
	for (const auto& candidate : candidates.Candidates) { ids.push_back(candidate.Draft.sId); }
	std::sort(ids.begin(), ids.end());
	REQUIRE(ids == std::vector<std::string>{ "draft-discard", "draft-later", "draft-recover" });

	const auto recovered = restarted->ResolveCandidate("draft-recover", app::E_DRAFT_DISPOSITION::Recover);
	REQUIRE(recovered.Session);
	REQUIRE(recovered.Session->sText == Utf8(u8"확정 본문 1 + 미저장"));
	REQUIRE(recovered.Session->nCursorPositionQchar == 4);
	REQUIRE(recovered.Session->bDirty);

	const auto discarded = restarted->ResolveCandidate("draft-discard", app::E_DRAFT_DISPOSITION::Discard);
	REQUIRE_FALSE(discarded.Session);
	REQUIRE_FALSE(dt::StoredDraft(repositories, "draft-discard"));

	const auto later = restarted->ResolveCandidate("draft-later", app::E_DRAFT_DISPOSITION::Later);
	REQUIRE_FALSE(later.Session);
	REQUIRE(dt::StoredDraft(repositories, "draft-later"));
	const auto reopened = restarted->OpenCard(cards[2]);
	REQUIRE(reopened.eOutcome == app::E_DRAFT_OUTCOME::NoOp);
	REQUIRE_FALSE(reopened.Session);
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_corrupted_draft_is_logged_and_blocked_from_listing_and_recovery
TEST_CASE("PLAN-W6-0159 a corrupted draft is logged and blocked from listing and recovery", "[w6][application][PLAN-W6-0159][WTL-CAP-NC-018]")
{
	dt::Store store;
	const auto card = Card(store);
	dt::Options options;
	options.wall = [] { return std::int64_t{ 9000 }; };
	options.ids = dt::FixedId("draft-corrupted");
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	REQUIRE(coordinator->OpenCard(card).Session);
	coordinator->UpdateSession("draft-corrupted", Utf8(u8"정상 초안"), 4);
	REQUIRE(coordinator->ProtectNow("draft-corrupted").eOutcome == app::E_DRAFT_OUTCOME::Ok);
	dt::Sql(store.database, u8"UPDATE drafts SET draft_text = '손상된 초안' WHERE id = 'draft-corrupted'");
	std::vector<dt::LogLine> lines;
	auto restarted = dt::MakeCoordinator(store.drafts);
	restarted->SetLogSink(Collect(lines));

	REQUIRE(restarted->RecoveryCandidates().Candidates.empty());
	REQUIRE(Contains(lines, Utf8(u8"복구 목록에서 차단"), app::E_DRAFT_LOG_LEVEL::Error));
	lines.clear();
	REQUIRE(restarted->ResolveCandidate("draft-corrupted", app::E_DRAFT_DISPOSITION::Recover).eOutcome
		== app::E_DRAFT_OUTCOME::Corrupt);
	REQUIRE(Contains(lines, Utf8(u8"복구·편집 진입을 차단"), app::E_DRAFT_LOG_LEVEL::Error));
	lines.clear();
	REQUIRE(restarted->OpenCard(card, app::E_DRAFT_DISPOSITION::Recover).eOutcome == app::E_DRAFT_OUTCOME::Corrupt);
	REQUIRE(Contains(lines, Utf8(u8"복구·편집 진입을 차단"), app::E_DRAFT_LOG_LEVEL::Error));

	// 버리기는 해시를 따지지 않는다. new 초안이 손상됐으면 입력기 열기도 막는다.
	REQUIRE(restarted->ResolveCandidate("draft-corrupted", app::E_DRAFT_DISPOSITION::Discard).eOutcome
		== app::E_DRAFT_OUTCOME::Ok);
	REQUIRE_FALSE(dt::StoredDraft(store.repositories, "draft-corrupted"));
	auto damaged = dt::MakeDraft("draft-new-bad", card.sDocumentId, std::nullopt, std::nullopt, "new", 0, 1);
	damaged.sDraftHash = "0";
	REQUIRE(store.repositories.CreateDraft(damaged) == storage::E_REPO_RESULT::Ok);
	lines.clear();
	REQUIRE(restarted->OpenNew(card.sDocumentId).eOutcome == app::E_DRAFT_OUTCOME::Corrupt);
	REQUIRE(Contains(lines, Utf8(u8"복구·편집 진입을 차단"), app::E_DRAFT_LOG_LEVEL::Error));
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_reentrant_write_coalesces_to_latest_snapshot
// 뒤의 두 절은 원본 finally(쓰기 중 표시 해제)와 신호 수신자의 세션 해제를 견디는 가장자리다.
TEST_CASE("PLAN-W6-0160 a reentrant write coalesces to the latest snapshot", "[w6][application][PLAN-W6-0160][WTL-CAP-PD-023]")
{
	dt::Store store;
	const auto card = Card(store);
	const std::string id = "draft-coalesced";

	SECTION("저장 중 재진입은 최신 한 건으로 합친다")
	{
		ReentrantStore reentrant(store.drafts);
		dt::Options options;
		options.wall = [] { return std::int64_t{ 5000 }; };
		options.ids = dt::FixedId(id);
		auto coordinator = dt::MakeCoordinator(reentrant, options);
		REQUIRE(coordinator->OpenCard(card).Session);
		const auto latest = Utf8(u8"가장 최신 스냅샷");
		bool reentered = false;
		reentrant.onWrite = [&] {
			if (reentered) { return; }
			reentered = true;
			coordinator->UpdateSession(id, latest, 9);
			REQUIRE(coordinator->ProtectNow(id).eOutcome == app::E_DRAFT_OUTCOME::NoOp);
		};
		coordinator->UpdateSession(id, Utf8(u8"오래된 스냅샷"), 5);

		coordinator->ProtectNow(id);

		const auto stored = dt::StoredDraft(store.repositories, id);
		REQUIRE(stored);
		REQUIRE(stored->sDraftText == latest);
		REQUIRE(stored->nCursorPositionQchar == 9);
		REQUIRE(reentrant.writes == 2);
	}

	SECTION("해시 예외 뒤의 다음 보호는 실제로 쓴다")
	{
		bool fail = false;
		dt::Options options;
		options.idleMs = 100;
		std::int64_t age = 0;
		options.age = [&] { return age; };
		options.ids = dt::FixedId(id);
		options.hash = [&](const std::string& _sText) {
			if (fail) { throw std::runtime_error("hash"); }
			return storage::TextHash(_sText);
		};
		auto coordinator = dt::MakeCoordinator(store.drafts, options);
		REQUIRE(coordinator->OpenCard(card).Session);
		coordinator->UpdateSession(id, "first", 5);
		fail = true;
		REQUIRE_THROWS_AS(coordinator->ProtectNow(id), std::runtime_error);
		age = 100000;
		// 입력 경로의 보호 예외는 삼킨다(원본 _protect_safely).
		REQUIRE(coordinator->UpdateSession(id, "second", 6).eOutcome == app::E_DRAFT_OUTCOME::Ok);
		fail = false;
		REQUIRE(coordinator->ProtectNow(id).eOutcome == app::E_DRAFT_OUTCOME::Ok);
		const auto stored = dt::StoredDraft(store.repositories, id);
		REQUIRE(stored);
		REQUIRE(stored->sDraftText == "second");
	}

	SECTION("보호 통지에서 세션을 해제해도 타이머를 다시 걸지 않는다")
	{
		dt::VirtualTimers timers;
		std::int64_t age = 0;
		dt::Options options;
		options.idleMs = 100;
		options.age = [&] { return age; };
		options.ids = dt::FixedId(id);
		options.scheduler = timers.Sink();
		app::C_DRAFT_COORDINATOR* pCoordinator = nullptr;
		options.protectedSink = [&](const app::S_DRAFT_PROTECTED_EVENT& _Event) {
			(void)pCoordinator->ReleaseSession(_Event.sDraftId);
		};
		auto coordinator = dt::MakeCoordinator(store.drafts, options);
		pCoordinator = coordinator.get();
		REQUIRE(coordinator->OpenCard(card).Session);
		coordinator->UpdateSession(id, "first", 5);
		age = 100000;
		const auto result = coordinator->UpdateSession(id, "second", 6);
		REQUIRE(result.eOutcome == app::E_DRAFT_OUTCOME::Ok);
		REQUIRE_FALSE(coordinator->Session(id));
		REQUIRE_FALSE(timers.IsActive(id));
		REQUIRE(timers.commands.back().eAction == app::E_DRAFT_SCHEDULER_ACTION::Cancel);
		REQUIRE(dt::StoredDraft(store.repositories, id));
	}
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_draft_write_failure_creates_emergency_copy
TEST_CASE("PLAN-W6-0161 a failed draft write leaves an emergency copy", "[w6][application][PLAN-W6-0161]")
{
	dt::Store store;
	const auto card = Card(store);
	const auto directory = store.directory.Path() / "nested" / "recovery";
	const auto file = directory / "draft-emergency.json";
	const auto text = Utf8(u8"DB 실패에도 보존할 본문");
	std::vector<std::string> messages;
	bool fileExistedAtNotify = false;
	std::vector<dt::LogLine> lines;
	dt::Options options;
	options.wall = [] { return std::int64_t{ 7000 }; };
	options.ids = dt::FixedId("draft-emergency");
	options.emergency = app::MakeFileDraftEmergencyWriter(directory);
	options.failed = [&](const app::S_DRAFT_FAILED_EVENT& _Event) {
		messages.push_back(_Event.sMessage);
		fileExistedAtNotify = std::filesystem::is_regular_file(file);
	};
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	coordinator->SetLogSink(Collect(lines));
	REQUIRE(coordinator->OpenCard(card).Session);
	coordinator->UpdateSession("draft-emergency", text, 5);
	dt::Sql(store.database, u8"CREATE TRIGGER fail_draft_insert BEFORE INSERT ON drafts "
		u8"BEGIN SELECT RAISE(ABORT, '의도한 draft 실패'); END");

	const auto result = coordinator->ProtectNow("draft-emergency");

	REQUIRE(result.eOutcome == app::E_DRAFT_OUTCOME::StorageFailure);
	REQUIRE(messages.size() == 1);
	REQUIRE(messages.front().find(Utf8(u8"의도한 draft 실패")) != std::string::npos);
	// 원본 순서: 비상 파일이 먼저 있고 그다음에 신호가 나간다.
	REQUIRE(fileExistedAtNotify);
	const std::string expected = "{\"draft_id\":\"draft-emergency\",\"document_id\":\"document-1\","
		"\"card_id\":\"card-1\",\"base_revision_id\":\"revision-1\",\"draft_text\":\"" + text +
		"\",\"cursor_position_qchar\":5,\"written_at_us\":7000}";
	REQUIRE(dt::ReadFile(file) == expected);
	REQUIRE(Contains(lines, Utf8(u8"recovery draft 저장에 실패했습니다"), app::E_DRAFT_LOG_LEVEL::Error));
	REQUIRE_FALSE(Contains(lines, Utf8(u8"비상 recovery 파일 저장에도 실패"), app::E_DRAFT_LOG_LEVEL::Error));

	// new 초안은 card_id·base_revision_id 가 null 이고 제어·따옴표 문자는 원본 json.dumps 처럼 이스케이프한다.
	dt::Options newOptions = options;
	newOptions.ids = dt::FixedId("draft-new-emergency");
	auto newCoordinator = dt::MakeCoordinator(store.drafts, newOptions);
	REQUIRE(newCoordinator->OpenNew(card.sDocumentId).Session);
	newCoordinator->UpdateSession("draft-new-emergency", "line\n\"q\"\\", 0);
	REQUIRE(newCoordinator->ProtectNow("draft-new-emergency").eOutcome == app::E_DRAFT_OUTCOME::StorageFailure);
	REQUIRE(dt::ReadFile(directory / "draft-new-emergency.json") ==
		"{\"draft_id\":\"draft-new-emergency\",\"document_id\":\"document-1\",\"card_id\":null,"
		"\"base_revision_id\":null,\"draft_text\":\"line\\n\\\"q\\\"\\\\\",\"cursor_position_qchar\":0,"
		"\"written_at_us\":7000}");

	// 비상 파일도 실패하면 기록만 남기고 신호는 그대로 나간다.
	dt::Options blockedOptions = options;
	blockedOptions.ids = dt::FixedId("draft-blocked");
	blockedOptions.emergency = app::MakeFileDraftEmergencyWriter(file);
	std::vector<dt::LogLine> blockedLines;
	auto blocked = dt::MakeCoordinator(store.drafts, blockedOptions);
	blocked->SetLogSink(Collect(blockedLines));
	REQUIRE(blocked->OpenNew(card.sDocumentId).Session);
	blocked->UpdateSession("draft-blocked", "x", 0);
	const auto before = messages.size();
	REQUIRE(blocked->ProtectNow("draft-blocked").eOutcome == app::E_DRAFT_OUTCOME::StorageFailure);
	REQUIRE(messages.size() == before + 1);
	REQUIRE(Contains(blockedLines, Utf8(u8"비상 recovery 파일 저장에도 실패"), app::E_DRAFT_LOG_LEVEL::Error));
}

// 대응 원본: tests/unit/test_draft_coordinator.py::test_draft_write_latency_samples_are_logged
TEST_CASE("PLAN-W6-0162 draft write latency samples are logged", "[w6][application][PLAN-W6-0162]")
{
	dt::Store store;
	const auto card = Card(store);
	std::int64_t performance = 0;
	std::vector<dt::LogLine> lines;
	dt::Options options;
	options.ids = dt::Ids("draft-perf");
	options.performance = [&] { performance += 1500000; return performance; };
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	coordinator->SetLogSink(Collect(lines));
	std::string hangul;
	for (int index = 0; index < 1024; ++index) { hangul += Utf8(u8"가"); }
	const std::vector<std::string> samples{ hangul, std::string(1024 * 1024, 'a'), std::string(10 * 1024 * 1024, 'a') };
	std::vector<std::size_t> bytes;

	for (const auto& text : samples) {
		const auto opened = coordinator->OpenCard(card);
		REQUIRE(opened.Session);
		coordinator->UpdateSession(opened.Session->sDraftId, text, 0);
		const auto result = coordinator->ProtectNow(opened.Session->sDraftId);
		REQUIRE(result.Measurement);
		bytes.push_back(result.Measurement->nTextBytes);
		REQUIRE(result.Measurement->dElapsedMs >= 0.0);
		coordinator->DiscardSession(opened.Session->sDraftId);
	}

	REQUIRE(bytes == std::vector<std::size_t>{ 3072, 1048576, 10485760 });
	const auto latency = Utf8(u8"draft recovery 쓰기 지연");
	REQUIRE(std::count_if(lines.begin(), lines.end(), [&](const dt::LogLine& _Line) {
		return _Line.message.find(latency) != std::string::npos; }) == 3);
	REQUIRE(Contains(lines, "bytes=3072 elapsed_ms=1.500", app::E_DRAFT_LOG_LEVEL::Info));
}

// 대응 원본: src/pynote/application/draft_coordinator.py 의 update_session·protect_now(CAP-TI-010).
// 파이썬 시험 트리에 대응 케이스가 따로 없어 pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-TI-010", "[WTL-CAP-TI-010][w6][application][WTL-CAP-NC-016]")
{
	dt::Store store;
	const auto card = Card(store);
	dt::VirtualTimers timers;
	int writes = 0;
	dt::Options options;
	options.ids = dt::FixedId("draft-dirty-rule");
	options.scheduler = timers.Sink();
	options.protectedSink = [&](const app::S_DRAFT_PROTECTED_EVENT&) { ++writes; };
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	const std::string id = "draft-dirty-rule";
	REQUIRE(coordinator->OpenCard(card).Session);
	REQUIRE(coordinator->UpdateSession(id, card.sBody, -1).eOutcome == app::E_DRAFT_OUTCOME::Invalid);
	REQUIRE(coordinator->UpdateSession("unknown", "x", -1).eOutcome == app::E_DRAFT_OUTCOME::Invalid);

	// dirty 는 기준 확정본과의 완전 불일치다 - 커서만 움직인 깨끗한 세션은 기록하지 않는다.
	const auto moved = coordinator->UpdateSession(id, card.sBody, 3);
	REQUIRE_FALSE(moved.Session->bDirty);
	REQUIRE(coordinator->ProtectNow(id).eOutcome == app::E_DRAFT_OUTCOME::NoOp);
	REQUIRE_FALSE(dt::StoredDraft(store.repositories, id));
	REQUIRE(coordinator->UpdateSession(id, card.sBody + " ", 0).Session->bDirty);

	// 본문이 그대로여도 커서가 바뀌면 새 recovery snapshot 을 남긴다.
	REQUIRE(coordinator->ProtectNow(id).eOutcome == app::E_DRAFT_OUTCOME::Ok);
	coordinator->UpdateSession(id, card.sBody + " ", 1);
	REQUIRE(coordinator->ProtectNow(id).eOutcome == app::E_DRAFT_OUTCOME::Ok);
	const auto stored = dt::StoredDraft(store.repositories, id);
	REQUIRE(stored);
	REQUIRE(stored->nCursorPositionQchar == 1);
	REQUIRE(writes == 2);
}

// 대응 원본: 없음. 원본 write_emergency_copy 는 제자리에 덮어쓰고 W2 Z4 계약 3·5절이 원자적 교체를
// 요구한다. pytest node ID 는 존재하지 않는다.
TEST_CASE("비상 사본의 두 번째 쓰기가 실패해도 첫 사본이 남고 임시 파일이 없다", "[w6][application][CAP-PD-024][WTL-CAP-PD-024]")
{
	dt::TempDirectory temporary;
	const auto directory = temporary.Path() / "recovery";
	const auto file = directory / "draft-atomic.json";
	FaultyFiles files;
	const auto writer = app::MakeFileDraftEmergencyWriter(directory, files);
	app::S_DRAFT_EMERGENCY_PAYLOAD payload{ "draft-atomic", "document-1", std::nullopt, std::nullopt,
		"first", 5, 1 };
	REQUIRE(writer(payload));
	const auto first = dt::ReadFile(file);
	payload.sDraftText = std::string(4096, 'b');

	SECTION("임시 파일 쓰기 실패")
	{
		files.failWrite = true;
		REQUIRE_FALSE(writer(payload));
		REQUIRE(dt::ReadFile(file) == first);
		REQUIRE(FileNames(directory) == std::vector<std::string>{ "draft-atomic.json" });
	}

	SECTION("교체 실패")
	{
		// 삭제 공유 없이 연 핸들이 있으면 교체가 실패한다.
		const HANDLE hHeld = ::CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
			nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		REQUIRE(hHeld != INVALID_HANDLE_VALUE);
		const bool written = writer(payload);
		::CloseHandle(hHeld);
		REQUIRE_FALSE(written);
		REQUIRE(dt::ReadFile(file) == first);
		REQUIRE(FileNames(directory) == std::vector<std::string>{ "draft-atomic.json" });
	}

	SECTION("성공한 재시도는 새 내용으로 교체한다")
	{
		REQUIRE(writer(payload));
		REQUIRE(dt::ReadFile(file).find(payload.sDraftText) != std::string::npos);
		REQUIRE(FileNames(directory) == std::vector<std::string>{ "draft-atomic.json" });
	}
}

// 대응 원본: src/pynote/application/draft_coordinator.py 의 protect_now. Qt 신호는 수신자 예외를 emit
// 밖으로 내보내지 않는다. 대응 시험 없음 - pytest node ID 는 존재하지 않는다.
TEST_CASE("보호·실패 통지 수신자의 예외는 결과를 바꾸지 않고 낡은 대기 snapshot 을 남기지 않는다", "[w6][application]")
{
	dt::Store store;
	const auto card = Card(store);
	const std::string id = "draft-throwing";
	app::C_DRAFT_COORDINATOR* pCoordinator = nullptr;
	int calls = 0;
	std::vector<dt::LogLine> lines;
	dt::Options options;
	options.ids = dt::FixedId(id);
	// 첫 통지에서 새 snapshot 을 대기시킨 뒤 매번 던진다.
	const auto queueThenThrow = [&] {
		if (++calls == 1) {
			pCoordinator->UpdateSession(id, "queued", 6);
			(void)pCoordinator->ProtectNow(id);
		}
		throw std::runtime_error("sink");
	};
	app::S_DRAFT_OPERATION_RESULT result;

	SECTION("보호 통지")
	{
		options.protectedSink = [&](const app::S_DRAFT_PROTECTED_EVENT&) { queueThenThrow(); };
		auto coordinator = dt::MakeCoordinator(store.drafts, options);
		pCoordinator = coordinator.get();
		coordinator->SetLogSink(Collect(lines));
		REQUIRE(coordinator->OpenCard(card).Session);
		coordinator->UpdateSession(id, "older", 5);

		REQUIRE_NOTHROW(result = coordinator->ProtectNow(id));

		REQUIRE(result.eOutcome == app::E_DRAFT_OUTCOME::Ok);
		REQUIRE(calls == 2);
		REQUIRE(dt::StoredDraft(store.repositories, id)->sDraftText == "queued");
		coordinator->UpdateSession(id, "newest", 6);
		REQUIRE_NOTHROW(result = coordinator->ProtectNow(id));
		REQUIRE(dt::StoredDraft(store.repositories, id)->sDraftText == "newest");
		REQUIRE(calls == 3);
		REQUIRE(Contains(lines, Utf8(u8"초안 보호 통지 수신자가 예외"), app::E_DRAFT_LOG_LEVEL::Error));
	}

	SECTION("실패 통지")
	{
		options.failed = [&](const app::S_DRAFT_FAILED_EVENT&) { queueThenThrow(); };
		auto coordinator = dt::MakeCoordinator(store.drafts, options);
		pCoordinator = coordinator.get();
		coordinator->SetLogSink(Collect(lines));
		REQUIRE(coordinator->OpenCard(card).Session);
		coordinator->UpdateSession(id, "older", 5);
		dt::Sql(store.database, u8"CREATE TRIGGER fail_draft_insert BEFORE INSERT ON drafts "
			u8"BEGIN SELECT RAISE(ABORT, 'fail'); END");

		REQUIRE_NOTHROW(result = coordinator->ProtectNow(id));

		REQUIRE(result.eOutcome == app::E_DRAFT_OUTCOME::StorageFailure);
		REQUIRE(result.eStorageResult != storage::E_REPO_RESULT::Ok);
		REQUIRE(calls == 1);
		REQUIRE(Contains(lines, Utf8(u8"초안 저장 실패 통지 수신자가 예외"), app::E_DRAFT_LOG_LEVEL::Error));
		dt::Sql(store.database, u8"DROP TRIGGER fail_draft_insert");
		coordinator->UpdateSession(id, "newest", 6);
		REQUIRE(coordinator->ProtectNow(id).eOutcome == app::E_DRAFT_OUTCOME::Ok);
		REQUIRE(dt::StoredDraft(store.repositories, id)->sDraftText == "newest");
	}
}

// 대응 원본: 없음. 원본의 ID 는 불변 문자열이라 이 경우가 없다. pytest node ID 는 존재하지 않는다.
TEST_CASE("통지 수신자가 호출자의 ID 문자열을 바꿔도 다른 세션을 건드리지 않는다", "[w6][application]")
{
	dt::Store store;
	const auto card = Card(store);
	dt::VirtualTimers timers;
	std::int64_t age = 0;
	std::string current = "draft-1";
	app::C_DRAFT_COORDINATOR* pCoordinator = nullptr;
	dt::Options options;
	options.idleMs = 100;
	options.age = [&] { return age; };
	options.scheduler = timers.Sink();
	// 페이지의 해제 경로처럼 세션을 풀고 자기 ID 자리에 다른 세션의 ID 를 담는다.
	options.protectedSink = [&](const app::S_DRAFT_PROTECTED_EVENT&) {
		(void)pCoordinator->ReleaseSession(current);
		current = "draft-2";
	};
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	pCoordinator = coordinator.get();
	REQUIRE(coordinator->OpenCard(card).Session->sDraftId == "draft-1");
	REQUIRE(coordinator->OpenNew(card.sDocumentId).Session->sDraftId == "draft-2");
	coordinator->UpdateSession(current, "first", 5);
	age = 100000;

	const auto result = coordinator->UpdateSession(current, "second", 6);

	REQUIRE(result.eOutcome == app::E_DRAFT_OUTCOME::Ok);
	REQUIRE_FALSE(result.Session);
	REQUIRE_FALSE(timers.IsActive("draft-2"));
	REQUIRE_FALSE(coordinator->Session("draft-1"));
}

// 대응 원본: src/pynote/infrastructure/database.py 의 transaction(중첩 거절 문구). 대응 시험 없음 -
// pytest node ID 는 존재하지 않는다.
TEST_CASE("트랜잭션이 시작되지 않은 초안 쓰기 실패는 앞선 오류가 아니라 그 사유를 통지한다", "[w6][application]")
{
	dt::Store store;
	const auto card = Card(store);
	const std::string id = "draft-begin";
	std::vector<std::string> messages;
	dt::Options options;
	options.ids = dt::FixedId(id);
	options.failed = [&](const app::S_DRAFT_FAILED_EVENT& _Event) { messages.push_back(_Event.sMessage); };
	auto coordinator = dt::MakeCoordinator(store.drafts, options);
	REQUIRE(coordinator->OpenCard(card).Session);
	coordinator->UpdateSession(id, "text", 4);
	REQUIRE_FALSE(store.database.Execute("SELECT * FROM no_such_table"));

	SECTION("중첩 트랜잭션")
	{
		dt::Sql(store.database, u8"BEGIN");
		// BEGIN 은 LastError 를 지우지 않는다 - 무관한 오류가 남아 있는 상태다.
		REQUIRE(store.database.LastError().find("no_such_table") != std::string::npos);
		REQUIRE(coordinator->ProtectNow(id).eOutcome == app::E_DRAFT_OUTCOME::StorageFailure);
		dt::Sql(store.database, u8"ROLLBACK");
		REQUIRE(messages == std::vector<std::string>{ Utf8(u8"중첩 트랜잭션은 지원하지 않습니다.") });
	}

	SECTION("닫힌 연결")
	{
		store.database.Close();
		REQUIRE(coordinator->ProtectNow(id).eOutcome == app::E_DRAFT_OUTCOME::StorageFailure);
		REQUIRE(messages == std::vector<std::string>{ Utf8(u8"연결이 열려 있지 않습니다.") });
	}

	SECTION("BEGIN 실패는 SQLite 문구를 유지한다")
	{
		storage::C_DATABASE other;
		REQUIRE(other.Open(store.path().string()));
		dt::Sql(other, u8"BEGIN IMMEDIATE");
		dt::Sql(store.database, u8"PRAGMA busy_timeout=0");
		REQUIRE(coordinator->ProtectNow(id).eOutcome == app::E_DRAFT_OUTCOME::StorageFailure);
		dt::Sql(other, u8"ROLLBACK");
		REQUIRE(messages.size() == 1);
		REQUIRE(messages.front().find("locked") != std::string::npos);
	}
}
