#include <catch_amalgamated.hpp>

#include "CCardList.h"
#include "CTextEditor.h"
#include "pynote/harness/app_fixture.h"

#include "pynote/core/application/workspace_state.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/win32_harness.h"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// 비정상 종료 뒤 남은 초안의 기동 복구와 창·앱을 닫을 때의 빈 카드 정리다. 원본은 src/pynote 의
// app.py(_resolve_startup_recovery·_resume_recoveries), ui/main_window.py(closeEvent),
// ui/card_editor.py(open_card·_cleanup_empty_card)다. 질문은 대역이 답하며 실입력은 만들지 않는다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::C_DEBUG_OUTPUT_CAPTURE;
	using pynote::harness::send_message;
	using pynote::harness::literals::operator""_s;
	using E_CHOICE = application::E_DRAFT_DISPOSITION;
	using E_CONTEXT = C_DOCUMENT_PAGE::E_RECOVERY_CONTEXT;

	struct S_SEED
	{
		std::string sDocumentId;
		std::string sCardId;
		std::string sDraftId;
	};

	struct S_ASK
	{
		std::string sDraftId;
		bool bCommittedIsNewer{ false };
		E_CONTEXT eContext{};
		std::size_t nWindows{ 0 };
	};

	// 확정 카드 하나와 그 카드의 남은 편집 초안이다. 초안 시각은 확정 리비전 기준 _nOffsetUs 다.
	S_SEED seed_recovery(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId, int _nNumber,
		std::int64_t _nOffsetUs = 1)
	{
		S_SEED Seed{ _sDocumentId,
			_Fixture.CreateCard(_sDocumentId, u8"확정 본문 "_s + std::to_string(_nNumber)),
			"draft-" + std::to_string(_nNumber) };
		_Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
		{
			std::vector<domain::S_CARD_REVISION> Revisions;
			REQUIRE(_Repositories.ListRevisions(Seed.sCardId, &Revisions) == storage::E_REPO_RESULT::Ok);
			REQUIRE(Revisions.size() == 1);
			domain::S_DRAFT Draft;
			Draft.sId = Seed.sDraftId;
			Draft.sDocumentId = _sDocumentId;
			Draft.sCardId = Seed.sCardId;
			Draft.eDraftKind = domain::E_DRAFT_KIND::Edit;
			Draft.sBaseRevisionId = Revisions.front().sId;
			Draft.sDraftText = u8"미저장 본문 "_s + std::to_string(_nNumber);
			Draft.sDraftHash = storage::TextHash(Draft.sDraftText);
			Draft.nCursorPositionQchar = 3;
			Draft.nUpdatedAtUs = Revisions.front().nCreatedAtUs + _nOffsetUs;
			REQUIRE(_Repositories.CreateDraft(Draft) == storage::E_REPO_RESULT::Ok);
		});
		return(Seed);
	}

	void save_window(C_APP_FIXTURE& _Fixture, const std::string& _sWindowId, const std::string& _sDocumentId)
	{
		_Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
		{
			domain::S_WORKSPACE_WINDOW Saved;
			REQUIRE(_Repositories.SaveWorkspaceWindow(_sWindowId, { _sDocumentId }, _sDocumentId, &Saved) ==
				storage::E_REPO_RESULT::Ok);
		});
	}

	// 마지막에 _sCardId 를 편집기에 열어 둔 문서 상태다.
	void save_editor_state(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId, const std::string& _sCardId)
	{
		const auto save = [&](storage::C_DATABASE& _Database, storage::C_REPOSITORIES& _Repositories)
		{
			application::S_DOCUMENT_UI_STATE State;
			State.sDocumentId = _sDocumentId;
			State.sEditorCardId = _sCardId;
			State.nEditorCursorQchar = 3;
			State.nUpdatedAtUs = 1;
			application::C_WORKSPACE_STATE_STORE Store(_Database, _Repositories, "window-0");
			REQUIRE(Store.SaveDocumentUiState(State) == storage::E_REPO_RESULT::Ok);
		};
		if (_Fixture.Running()) { save(_Fixture.App().Database(), _Fixture.App().Repositories()); }
		else { _Fixture.WithDatabase(save); }
	}

	// 질문을 적고 갈래별 답을 돌려준다. _Asks 는 픽스처보다 오래 산다.
	void answer(C_APP_FIXTURE& _Fixture, std::vector<S_ASK>& _Asks, E_CHOICE _eStartup,
		E_CHOICE _eOpen = E_CHOICE::Later)
	{
		_Fixture.OnAskRecovery = [&_Asks, _eStartup, _eOpen](
			const application::S_DRAFT_RECOVERY_CANDIDATE& _Candidate, E_CONTEXT _eContext)
		{
			_Asks.push_back({ _Candidate.Draft.sId, _Candidate.bCommittedIsNewer, _eContext,
				C_APP_FIXTURE::NativeMainWindowCount() });
			return(_eContext == E_CONTEXT::Startup ? _eStartup : _eOpen);
		};
	}

	std::optional<std::string> editor_card(C_MAIN& _Window) { return(_Window.DocumentPage().EditorCardId()); }
	std::wstring editor_text(C_MAIN& _Window) { return(_Window.DocumentPage().Editor().PlainText()); }
	std::size_t cursor(C_MAIN& _Window) { return(_Window.DocumentPage().Editor().CursorPosition()); }

	bool dirty_marker(C_MAIN& _Window, const std::string& _sCardId)
	{
		return(_Window.DocumentPage().CardList().Projection()->IsCardDirty(_sCardId));
	}

	bool has_draft(C_APP_FIXTURE& _Fixture, const S_SEED& _Seed)
	{
		const auto Drafts = _Fixture.Drafts(_Seed.sDocumentId);
		return(std::any_of(Drafts.begin(), Drafts.end(),
			[&](const domain::S_DRAFT& _Draft) { return(_Draft.sId == _Seed.sDraftId); }));
	}

	std::vector<std::string> asked_drafts(const std::vector<S_ASK>& _Asks)
	{
		std::vector<std::string> Result;
		for (const S_ASK& Ask : _Asks) { Result.push_back(Ask.sDraftId); }
		std::sort(Result.begin(), Result.end());
		return(Result);
	}

	C_MAIN& window_of(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
	{
		for (C_MAIN* pWindow : _Fixture.App().Windows())
		{
			if (pWindow->DocumentId() == _sDocumentId) { return(*pWindow); }
		}
		throw std::runtime_error("recovery test: no window owns the document");
	}

	// ---- 시작 복구: 창 하나, 초안 하나 ----
	struct S_SINGLE
	{
		std::vector<S_ASK> Asks;
		C_APP_FIXTURE Fixture;
		S_SEED Seed;

		explicit S_SINGLE(E_CHOICE _eStartup, E_CHOICE _eOpen = E_CHOICE::Later, std::int64_t _nOffsetUs = 1)
		{
			Seed = seed_recovery(Fixture, Fixture.CreateDocument(u8"복구 문서"_s, 1), 1, _nOffsetUs);
			save_window(Fixture, "window-0", Seed.sDocumentId);
			answer(Fixture, Asks, _eStartup, _eOpen);
			Fixture.Start();
			REQUIRE(Asks.size() == 1);
			REQUIRE(Fixture.WindowCount() == 1);
		}
		C_MAIN& Window() { return(Fixture.Window(0)); }
	};

	// ---- 한 문서의 초안 둘, 마지막 편집 카드는 둘째 ----
	struct S_PAIR
	{
		std::vector<S_ASK> Asks;
		C_APP_FIXTURE Fixture;
		S_SEED First;
		S_SEED Second;

		explicit S_PAIR(E_CHOICE _eStartup)
		{
			const std::string sDocumentId = Fixture.CreateDocument(u8"복구 배치 문서"_s, 1);
			First = seed_recovery(Fixture, sDocumentId, 1);
			Second = seed_recovery(Fixture, sDocumentId, 2);
			save_window(Fixture, "window-0", sDocumentId);
			save_editor_state(Fixture, sDocumentId, Second.sCardId);
			answer(Fixture, Asks, _eStartup);
			Fixture.Start();
			REQUIRE(Fixture.WindowCount() == 1);
			CHECK(asked_drafts(Asks) == std::vector<std::string>{ First.sDraftId, Second.sDraftId });
		}
		C_MAIN& Window() { return(Fixture.Window(0)); }
		void CheckPreserved()
		{
			CHECK(has_draft(Fixture, First));
			CHECK(has_draft(Fixture, Second));
			CHECK(Fixture.RevisionCount(First.sCardId) == 1);
			CHECK(Fixture.RevisionCount(Second.sCardId) == 1);
			CHECK(dirty_marker(Window(), First.sCardId));
			CHECK(dirty_marker(Window(), Second.sCardId));
		}
	};

	// "나중에" 로 시작해 다른 문서를 다녀온 뒤 직접 연다(원본 test_later_suppression_user_reselection).
	void run_reselection(E_CHOICE _eChoice)
	{
		std::vector<S_ASK> Asks;
		C_APP_FIXTURE Fixture;
		const S_SEED Seed = seed_recovery(Fixture, Fixture.CreateDocument(u8"복구 문서"_s, 1), 1);
		const std::string sOtherId = Fixture.CreateDocument(u8"전환 대상 문서"_s, 2);
		save_window(Fixture, "window-0", Seed.sDocumentId);
		save_editor_state(Fixture, Seed.sDocumentId, Seed.sCardId);
		answer(Fixture, Asks, E_CHOICE::Later, _eChoice);
		Fixture.Start();
		C_MAIN& Window = Fixture.Window(0);
		for (int nAttempt = 0; nAttempt < 2; ++nAttempt)
		{
			REQUIRE(Window.OpenDocumentLocal(sOtherId));
			save_editor_state(Fixture, Seed.sDocumentId, Seed.sCardId);
			REQUIRE(Window.OpenDocumentLocal(Seed.sDocumentId));
			CHECK_FALSE(editor_card(Window));
		}
		CHECK(Asks.size() == 1);
		CHECK(has_draft(Fixture, Seed));

		CHECK(Window.OpenCard(Seed.sCardId) == (_eChoice != E_CHOICE::Later));
		REQUIRE(Asks.size() == 2);
		CHECK(Asks[1].eContext == E_CONTEXT::OpenCard);
		if (_eChoice == E_CHOICE::Later)
		{
			CHECK_FALSE(editor_card(Window));
			CHECK(has_draft(Fixture, Seed));
			return;
		}
		CHECK(editor_card(Window) == Seed.sCardId);
		CHECK(editor_text(Window) == (_eChoice == E_CHOICE::Recover ? L"미저장 본문 1" : L"확정 본문 1"));
		CHECK(has_draft(Fixture, Seed) == (_eChoice == E_CHOICE::Recover));
		CHECK(Fixture.App().RecoveryState()->LaterCardIds.empty());
	}

	std::wstring question(bool _bCommittedIsNewer, E_CONTEXT _eContext)
	{
		application::S_DRAFT_RECOVERY_CANDIDATE Candidate;
		Candidate.sCommittedText = u8"확정 본문"_s;
		Candidate.Draft.sDraftText = u8"문구 확인 recovery draft"_s;
		Candidate.bCommittedIsNewer = _bCommittedIsNewer;
		return(ComposeRecoveryQuestion(Candidate, _eContext));
	}

	void check_question(const std::wstring& _sQuestion, const std::wstring& _sText,
		const std::wstring& _sInformative)
	{
		CHECK(_sQuestion.starts_with(_sText + L"\n" + _sInformative + L"\n"));
		CHECK(_sQuestion.find(L"[확정본]\n확정 본문\n\n[recovery draft]\n문구 확인 recovery draft") !=
			std::wstring::npos);
	}

	// 두 문서 두 창의 초안을 한 번에 처분한다(원본 test_global_recovery_batches_choice).
	void run_batch(E_CHOICE _eChoice)
	{
		std::vector<S_ASK> Asks;
		C_APP_FIXTURE Fixture;
		const S_SEED First = seed_recovery(Fixture, Fixture.CreateDocument(u8"복구 문서 1"_s, 1), 1);
		const S_SEED Second = seed_recovery(Fixture, Fixture.CreateDocument(u8"복구 문서 2"_s, 2), 2);
		save_window(Fixture, "window-0", First.sDocumentId);
		save_window(Fixture, "window-1", Second.sDocumentId);
		answer(Fixture, Asks, _eChoice);
		Fixture.Start();
		REQUIRE(Fixture.WindowCount() == 2);
		REQUIRE(Asks.size() == 2);
		CHECK(Asks[0].nWindows == 0);
		CHECK(Asks[1].nWindows == 0);
		if (_eChoice == E_CHOICE::Recover)
		{
			CHECK(editor_text(window_of(Fixture, First.sDocumentId)) == L"미저장 본문 1");
			CHECK(editor_text(window_of(Fixture, Second.sDocumentId)) == L"미저장 본문 2");
		}
		else
		{
			CHECK(Fixture.Drafts(First.sDocumentId).empty());
			CHECK(Fixture.Drafts(Second.sDocumentId).empty());
		}
	}

	// "나중에" 카드를 직접 열고 문서를 옮긴다(원본 test_global_later_suppression_stays_released).
	void run_moved_document(bool _bNewWindow)
	{
		std::vector<S_ASK> Asks;
		C_APP_FIXTURE Fixture;
		const S_SEED Seed = seed_recovery(Fixture, Fixture.CreateDocument(u8"이동 문서"_s, 1), 1);
		const std::string sOtherId = Fixture.CreateDocument(u8"다른 창 문서"_s, 2);
		const std::string sReplacementId = Fixture.CreateDocument(u8"교체 문서"_s, 3);
		save_window(Fixture, "window-0", Seed.sDocumentId);
		save_window(Fixture, "window-1", sOtherId);
		save_editor_state(Fixture, Seed.sDocumentId, Seed.sCardId);
		answer(Fixture, Asks, E_CHOICE::Later, E_CHOICE::Discard);
		Fixture.Start();
		C_MAIN& Source = window_of(Fixture, Seed.sDocumentId);
		C_MAIN& Destination = window_of(Fixture, sOtherId);
		CHECK_FALSE(editor_card(Source));
		REQUIRE(Source.OpenCard(Seed.sCardId));
		CHECK_FALSE(has_draft(Fixture, Seed));
		REQUIRE(Fixture.App().OpenDocument(Source.Token(), sReplacementId));
		if (_bNewWindow)
		{
			REQUIRE(Fixture.App().OpenDocumentInNewWindow(Seed.sDocumentId));
			CHECK(Fixture.WindowCount() == 3);
		}
		else { REQUIRE(Fixture.App().OpenDocument(Destination.Token(), Seed.sDocumentId)); }
		CHECK(editor_card(window_of(Fixture, Seed.sDocumentId)) == Seed.sCardId);
		CHECK(Fixture.App().RecoveryState()->LaterCardIds.empty());
		CHECK(Asks.size() == 2);
	}

	// 보관·휴지통 문서의 초안은 창을 만들지 않고 남긴다.
	void run_ineligible(const char* _pszColumn)
	{
		std::vector<S_ASK> Asks;
		C_APP_FIXTURE Fixture;
		const std::string sRetainedId = Fixture.CreateDocument(u8"유지할 문서"_s, 1);
		const S_SEED Seed = seed_recovery(Fixture, Fixture.CreateDocument(u8"열 수 없는 문서"_s, 2), 1);
		save_window(Fixture, "window-0", sRetainedId);
		Fixture.Execute(std::string("UPDATE documents SET ") + _pszColumn + " = 100 WHERE id = '" +
			Seed.sDocumentId + "'");
		answer(Fixture, Asks, E_CHOICE::Recover);
		Fixture.Start();
		REQUIRE(Fixture.WindowCount() == 1);
		CHECK(Fixture.Window(0).DocumentId() == sRetainedId);
		std::vector<domain::S_DOCUMENT> Documents;
		REQUIRE(Fixture.App().Repositories().ListDocuments(&Documents) == storage::E_REPO_RESULT::Ok);
		CHECK(Documents.size() == 2);
		CHECK(has_draft(Fixture, Seed));
		CHECK(Fixture.RevisionCount(Seed.sCardId) == 1);
	}

	// 문서마다 초안 둘(표시 카드는 둘째). 소유 창이 없으면 새 창을 만든다(원본 owner_document_matrix).
	void run_matrix(int _nDocuments, bool _bOwnerPresent)
	{
		std::vector<S_ASK> Asks;
		C_APP_FIXTURE Fixture;
		if (!_bOwnerPresent)
		{
			save_window(Fixture, "window-retained", Fixture.CreateDocument(u8"유지 문서"_s, 1));
		}
		std::vector<std::pair<S_SEED, S_SEED>> Pairs;
		for (int i = 0; i < _nDocuments; ++i)
		{
			const std::string sDocumentId = Fixture.CreateDocument(u8"행렬 문서 "_s + std::to_string(i), 2 + i);
			const S_SEED First = seed_recovery(Fixture, sDocumentId, i * 10 + 1);
			const S_SEED Second = seed_recovery(Fixture, sDocumentId, i * 10 + 2);
			if (_bOwnerPresent) { save_window(Fixture, "window-" + std::to_string(i), sDocumentId); }
			save_editor_state(Fixture, sDocumentId, Second.sCardId);
			Pairs.emplace_back(First, Second);
		}
		answer(Fixture, Asks, E_CHOICE::Recover);
		Fixture.Start();
		CHECK(Fixture.WindowCount() == static_cast<std::size_t>(_nDocuments + (_bOwnerPresent ? 0 : 1)));
		for (std::size_t i = 0; i < Pairs.size(); ++i)
		{
			const auto& [First, Second] = Pairs[i];
			C_MAIN& Window = window_of(Fixture, First.sDocumentId);
			CHECK(editor_card(Window) == Second.sCardId);
			CHECK(editor_text(Window) == L"미저장 본문 " + std::to_wstring(i * 10 + 2));
			CHECK(cursor(Window) == 3);
			CHECK(has_draft(Fixture, First));
			CHECK(has_draft(Fixture, Second));
			CHECK(dirty_marker(Window, First.sCardId));
		}
	}

	// ---- 빈 카드 정리 ----
	// 연결된 깨끗한 빈 카드를 만든다(원본 _save_empty_connected_card).
	std::string open_empty_card(C_APP_FIXTURE& _Fixture, C_MAIN& _Window)
	{
		const std::string sCardId = _Fixture.CreateCard(*_Window.DocumentId(), u8"비울 확정 본문"_s);
		REQUIRE(_Window.DocumentPage().Refresh());
		REQUIRE(_Window.OpenCard(sCardId));
		const HWND hEditor = _Window.DocumentPage().EditorHwnd();
		send_message(hEditor, EM_SETSEL, 0, -1);
		send_message(hEditor, WM_CLEAR, 0, 0);
		REQUIRE(_Window.DocumentPage().Save());
		REQUIRE(_Fixture.Card(sCardId).sBody.empty());
		return(sCardId);
	}

	// 큐를 비우지 않는다 - 마지막 창의 은퇴 메시지를 처리하면 저장소가 닫힌다. 창 HWND 파괴는 동기다.
	void close_window(C_APP_FIXTURE& _Fixture, C_MAIN& _Window)
	{
		_Fixture.App().RequestCloseWindow(_Window.Token());
	}

	constexpr const char* DENY_DELETE =
		"CREATE TRIGGER deny_delete BEFORE UPDATE OF deleted_at_us ON cards "
		"BEGIN SELECT RAISE(ABORT, 'denied'); END";

	// ---- 제품 상자 ----
	int g_nBoxButton = 0;

	BOOL CALLBACK press_dialog(HWND _hWnd, LPARAM)
	{
		wchar_t Class[16]{};
		::GetClassNameW(_hWnd, Class, 16);
		if (std::wstring_view(Class) != L"#32770") { return(TRUE); }
		::PostMessageW(_hWnd, WM_COMMAND, g_nBoxButton, 0);
		return(FALSE);
	}

	void CALLBACK press_box(HWND, UINT, UINT_PTR, DWORD)
	{
		::EnumThreadWindows(::GetCurrentThreadId(), &press_dialog, 0);
	}

	E_CHOICE ask_production(int _nButton)
	{
		g_nBoxButton = _nButton;
		const UINT_PTR nTimer = ::SetTimer(nullptr, 0, 50, &press_box);
		const E_CHOICE eChoice = ProductionServices().AskRecovery(nullptr,
			application::S_DRAFT_RECOVERY_CANDIDATE{}, E_CONTEXT::Startup);
		::KillTimer(nullptr, nTimer);
		return(eChoice);
	}
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_startup_recovery_precedes_workspace_and_applies_three_choices[recover]
TEST_CASE("PLAN-W6-0048 start-up recovery asks before any window and recover reopens the draft", "[W6-app][PLAN-W6-0048][WTL-CAP-FI-013]")
{
	S_SINGLE App(E_CHOICE::Recover);
	CHECK(App.Asks[0].eContext == E_CONTEXT::Startup);
	CHECK(App.Asks[0].nWindows == 0);
	CHECK(editor_card(App.Window()) == App.Seed.sCardId);
	CHECK(editor_text(App.Window()) == L"미저장 본문 1");
	CHECK(App.Window().DocumentPage().HasDirtySession());
	CHECK(has_draft(App.Fixture, App.Seed));
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_startup_recovery_precedes_workspace_and_applies_three_choices[discard]
TEST_CASE("PLAN-W6-0049 start-up recovery discard removes the draft and keeps the committed card", "[W6-app][PLAN-W6-0049]")
{
	S_SINGLE App(E_CHOICE::Discard);
	CHECK(App.Asks[0].nWindows == 0);
	CHECK(App.Fixture.Drafts(App.Seed.sDocumentId).empty());
	CHECK_FALSE(editor_card(App.Window()));
	CHECK(App.Fixture.Card(App.Seed.sCardId).sBody == u8"확정 본문 1"_s);
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_startup_recovery_precedes_workspace_and_applies_three_choices[later]
TEST_CASE("PLAN-W6-0050 start-up recovery later keeps the draft until the card is opened again", "[W6-app][PLAN-W6-0050]")
{
	S_SINGLE App(E_CHOICE::Later, E_CHOICE::Discard);
	CHECK(has_draft(App.Fixture, App.Seed));
	REQUIRE(App.Window().OpenCard(App.Seed.sCardId));
	REQUIRE(App.Asks.size() == 2);
	CHECK(App.Asks[1].eContext == E_CONTEXT::OpenCard);
	CHECK_FALSE(has_draft(App.Fixture, App.Seed));
	CHECK(editor_text(App.Window()) == L"확정 본문 1");
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_startup_entrypoints_share_recovery_and_later_policy[recover-manager]
TEST_CASE("PLAN-W6-0051 recovering two drafts shows the last edited card and keeps both drafts", "[W6-app][PLAN-W6-0051]")
{
	S_PAIR App(E_CHOICE::Recover);
	CHECK(App.Asks.size() == 2);
	CHECK(editor_card(App.Window()) == App.Second.sCardId);
	CHECK(editor_text(App.Window()) == L"미저장 본문 2");
	App.CheckPreserved();
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_startup_entrypoints_share_recovery_and_later_policy[later-manager]
TEST_CASE("PLAN-W6-0053 later for two drafts restores no editor and asks nothing more", "[W6-app][PLAN-W6-0053]")
{
	S_PAIR App(E_CHOICE::Later);
	CHECK(App.Asks.size() == 2);
	CHECK_FALSE(editor_card(App.Window()));
	App.CheckPreserved();
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_later_suppression_user_reselection_follows_three_choices[later]
TEST_CASE("PLAN-W6-0055 choosing later again on reselection keeps the draft closed", "[W6-app][PLAN-W6-0055][WTL-CAP-FI-088]")
{
	run_reselection(E_CHOICE::Later);
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_later_suppression_user_reselection_follows_three_choices[recover]
TEST_CASE("PLAN-W6-0056 recover on reselection opens the kept draft", "[W6-app][PLAN-W6-0056]")
{
	run_reselection(E_CHOICE::Recover);
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_later_suppression_user_reselection_follows_three_choices[discard]
TEST_CASE("PLAN-W6-0057 discard on reselection opens the committed card", "[W6-app][PLAN-W6-0057]")
{
	run_reselection(E_CHOICE::Discard);
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_stale_recovery_draft_opens_then_protects_and_ctrl_s_safely
TEST_CASE("PLAN-W6-0068 a stale draft opens at its cursor and saves one new revision", "[W6-app][PLAN-W6-0068]")
{
	S_SINGLE App(E_CHOICE::Later, E_CHOICE::Recover, -1);
	REQUIRE(App.Window().OpenCard(App.Seed.sCardId));
	REQUIRE(App.Asks.size() == 2);
	CHECK(App.Asks[1].bCommittedIsNewer);
	CHECK(App.Fixture.App().DraftCoordinator().Session(App.Seed.sDraftId).has_value());
	CHECK(editor_text(App.Window()) == L"미저장 본문 1");
	CHECK(cursor(App.Window()) == 3);
	C_APP_FIXTURE::Type(App.Window(), L"X");
	REQUIRE(App.Window().DocumentPage().Save());
	CHECK(App.Fixture.Card(App.Seed.sCardId).sBody == u8"미저장X 본문 1"_s);
	CHECK(App.Fixture.RevisionCount(App.Seed.sCardId) == 2);
	CHECK(App.Fixture.Drafts(App.Seed.sDocumentId).empty());
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_equal_timestamp_discard_opens_committed_then_saves_safely
TEST_CASE("PLAN-W6-0069 discarding an equal time draft opens the committed card and saves safely", "[W6-app][PLAN-W6-0069]")
{
	S_SINGLE App(E_CHOICE::Later, E_CHOICE::Discard, 0);
	REQUIRE(App.Window().OpenCard(App.Seed.sCardId));
	REQUIRE(App.Asks.size() == 2);
	CHECK(App.Asks[1].bCommittedIsNewer);
	CHECK_FALSE(has_draft(App.Fixture, App.Seed));
	CHECK(editor_text(App.Window()) == L"확정 본문 1");
	App.Window().DocumentPage().Editor().SetCursorPosition(0);
	C_APP_FIXTURE::Type(App.Window(), L"X");
	REQUIRE(App.Window().DocumentPage().Save());
	CHECK(App.Fixture.Card(App.Seed.sCardId).sBody == u8"X확정 본문 1"_s);
	CHECK(App.Fixture.RevisionCount(App.Seed.sCardId) == 2);
	CHECK(App.Fixture.Drafts(App.Seed.sDocumentId).empty());
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_recovery_dialog_text_matches_timestamp_relation[False-manager]
TEST_CASE("PLAN-W6-0070 the start-up question says the draft is newer", "[W6-app][PLAN-W6-0070]")
{
	check_question(question(false, E_CONTEXT::Startup), L"확정본보다 새로운 recovery draft가 있습니다.",
		L"복구하면 초안 편집을 계속하고, 나중에는 초안을 보존합니다.");
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_recovery_dialog_text_matches_timestamp_relation[False-editor]
TEST_CASE("PLAN-W6-0072 the card open question says the draft is newer", "[W6-app][PLAN-W6-0072]")
{
	check_question(question(false, E_CONTEXT::OpenCard), L"확정본보다 새로운 recovery draft가 있습니다.",
		L"복구하면 초안으로 편집을 계속합니다.");
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_recovery_dialog_text_matches_timestamp_relation[True-manager]
TEST_CASE("PLAN-W6-0073 the start-up question says the committed card is newer", "[W6-app][PLAN-W6-0073]")
{
	check_question(question(true, E_CONTEXT::Startup), L"확정본이 recovery draft보다 새롭습니다.",
		L"복구하면 초안 편집을 계속하고, 나중에는 초안을 보존합니다.");
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_recovery_dialog_text_matches_timestamp_relation[True-editor]
TEST_CASE("PLAN-W6-0075 the card open question says the committed card is newer", "[W6-app][PLAN-W6-0075]")
{
	check_question(question(true, E_CONTEXT::OpenCard), L"확정본이 recovery draft보다 새롭습니다.",
		L"복구하면 초안으로 편집을 계속합니다.");
}

// 대응 원본: tests/ui/test_multiwindow.py::test_global_recovery_batches_choice_before_restoring_multiple_windows[recover]
TEST_CASE("PLAN-W6-0096 two windows are asked before restore and both recover", "[W6-app][PLAN-W6-0096]")
{
	run_batch(E_CHOICE::Recover);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_global_recovery_batches_choice_before_restoring_multiple_windows[discard]
TEST_CASE("PLAN-W6-0097 two windows are asked before restore and both discard", "[W6-app][PLAN-W6-0097]")
{
	run_batch(E_CHOICE::Discard);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_global_later_suppression_expires_when_window_manager_restarts
TEST_CASE("PLAN-W6-0098 later lasts only until the application restarts", "[W6-app][PLAN-W6-0098][WTL-CAP-NC-020]")
{
	S_SINGLE App(E_CHOICE::Later);
	save_editor_state(App.Fixture, App.Seed.sDocumentId, App.Seed.sCardId);
	App.Fixture.Stop();
	App.Fixture.Start();
	REQUIRE(App.Asks.size() == 2);
	CHECK(App.Asks[1].eContext == E_CONTEXT::Startup);
	CHECK_FALSE(editor_card(App.Window()));
	CHECK(has_draft(App.Fixture, App.Seed));
}

// 대응 원본: tests/ui/test_multiwindow.py::test_global_later_suppression_stays_released_after_document_moves[existing_window]
TEST_CASE("PLAN-W6-0099 a reopened later card restores in another existing window", "[W6-app][PLAN-W6-0099]")
{
	run_moved_document(false);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_global_later_suppression_stays_released_after_document_moves[new_window]
TEST_CASE("PLAN-W6-0100 a reopened later card restores in a new window", "[W6-app][PLAN-W6-0100]")
{
	run_moved_document(true);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_global_recovery_keeps_workspace_nonfirst_card_and_defers_the_rest
TEST_CASE("PLAN-W6-0101 the workspace card stays displayed and the other draft is deferred", "[W6-app][PLAN-W6-0101]")
{
	S_PAIR App(E_CHOICE::Recover);
	CHECK(editor_card(App.Window()) == App.Second.sCardId);
	CHECK(cursor(App.Window()) == 3);
	// 복구한 카드를 다시 열어도 묻지 않는다.
	REQUIRE(App.Window().OpenCard(App.Second.sCardId));
	CHECK(App.Asks.size() == 2);
	App.CheckPreserved();
}

// 대응 원본: tests/ui/test_multiwindow.py::test_global_recovery_creates_distinct_owner_for_each_unclaimed_document
TEST_CASE("PLAN-W6-0102 each unclaimed document gets its own window with its draft", "[W6-app][PLAN-W6-0102]")
{
	std::vector<S_ASK> Asks;
	C_APP_FIXTURE Fixture;
	const S_SEED First = seed_recovery(Fixture, Fixture.CreateDocument(u8"미소유 복구 1"_s, 1), 1);
	const S_SEED Second = seed_recovery(Fixture, Fixture.CreateDocument(u8"미소유 복구 2"_s, 2), 2);
	answer(Fixture, Asks, E_CHOICE::Recover);
	Fixture.Start();
	REQUIRE(Fixture.WindowCount() == 2);
	CHECK(editor_text(window_of(Fixture, First.sDocumentId)) == L"미저장 본문 1");
	CHECK(editor_text(window_of(Fixture, Second.sDocumentId)) == L"미저장 본문 2");
	CHECK(dirty_marker(window_of(Fixture, First.sDocumentId), First.sCardId));
	CHECK(has_draft(Fixture, First));
	CHECK(has_draft(Fixture, Second));
}

// 대응 원본: tests/ui/test_multiwindow.py::test_global_recovery_new_owner_honors_nonfirst_workspace_candidate
TEST_CASE("PLAN-W6-0103 a new window honours the last edited candidate card", "[W6-app][PLAN-W6-0103]")
{
	run_matrix(1, false);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_global_recovery_skips_ineligible_document_without_creating_window[archived]
TEST_CASE("PLAN-W6-0104 recovery of an archived document opens no window", "[W6-app][PLAN-W6-0104]")
{
	run_ineligible("archived_at_us");
}

// 대응 원본: tests/ui/test_multiwindow.py::test_global_recovery_skips_ineligible_document_without_creating_window[trashed]
TEST_CASE("PLAN-W6-0105 recovery of a trashed document opens no window", "[W6-app][PLAN-W6-0105]")
{
	run_ineligible("trashed_at_us");
}

// 대응 원본: tests/ui/test_multiwindow.py::test_global_recovery_owner_document_matrix[1-True]
TEST_CASE("PLAN-W6-0106 one owned document recovers in its window", "[W6-app][PLAN-W6-0106]")
{
	run_matrix(1, true);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_global_recovery_owner_document_matrix[1-False]
TEST_CASE("PLAN-W6-0107 one unowned document recovers in a new window", "[W6-app][PLAN-W6-0107]")
{
	run_matrix(1, false);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_global_recovery_owner_document_matrix[2-True]
TEST_CASE("PLAN-W6-0108 two owned documents recover in their windows", "[W6-app][PLAN-W6-0108]")
{
	run_matrix(2, true);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_global_recovery_owner_document_matrix[2-False]
TEST_CASE("PLAN-W6-0109 two unowned documents recover in two new windows", "[W6-app][PLAN-W6-0109]")
{
	run_matrix(2, false);
}

// 대응 원본: 없음. 원본 resume_recovery_card 의 앱 주도 교체만 따로 보는 파이썬 시험이 없다.
// pytest node ID 는 존재하지 않는다.
TEST_CASE("recovery replaces a clean card restored by the window with the draft card", "[W6-app]")
{
	std::vector<S_ASK> Asks;
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed_recovery(Fixture, Fixture.CreateDocument(u8"교체 문서"_s, 1), 1);
	const std::string sCleanId = Fixture.CreateCard(Seed.sDocumentId, u8"깨끗한 카드"_s);
	save_window(Fixture, "window-0", Seed.sDocumentId);
	save_editor_state(Fixture, Seed.sDocumentId, sCleanId);
	answer(Fixture, Asks, E_CHOICE::Recover);
	Fixture.Start();
	CHECK(editor_card(Fixture.Window(0)) == Seed.sCardId);
	CHECK(editor_text(Fixture.Window(0)) == L"미저장 본문 1");
	CHECK(Fixture.Card(sCleanId).sBody == u8"깨끗한 카드"_s);
	CHECK(Fixture.RevisionCount(sCleanId) == 1);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_real_window_close_cleans_empty_after_state_save_and_restarts_blank
TEST_CASE("closing a window trashes the clean empty card and restarts blank", "[W6-app]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const std::string sDocumentId = *Window.DocumentId();
	const std::string sCardId = open_empty_card(Fixture, Window);
	close_window(Fixture, Window);
	CHECK(C_APP_FIXTURE::NativeMainWindowCount() == 0);
	CHECK(Fixture.Card(sCardId).nDeletedAtUs);
	Fixture.Stop();
	Fixture.Start();
	CHECK(Fixture.Window(0).DocumentId() == sDocumentId);
	CHECK_FALSE(editor_card(Fixture.Window(0)));
	CHECK(editor_text(Fixture.Window(0)).empty());
}

// 대응 원본: tests/ui/test_multiwindow.py::test_app_quit_approval_cleans_all_windows_after_all_state_saves
TEST_CASE("quitting trashes only the empty card of every window", "[W6-app]")
{
	C_APP_FIXTURE Fixture;
	const std::string sFirstId = Fixture.CreateDocument(u8"빈 카드 문서"_s, 1);
	const std::string sSecondId = Fixture.CreateDocument(u8"본문 카드 문서"_s, 2);
	const std::string sKeptId = Fixture.CreateCard(sSecondId, u8"남는 본문"_s);
	save_window(Fixture, "window-0", sFirstId);
	save_window(Fixture, "window-1", sSecondId);
	Fixture.Start();
	const std::string sEmptyId = open_empty_card(Fixture, window_of(Fixture, sFirstId));
	REQUIRE(window_of(Fixture, sSecondId).OpenCard(sKeptId));
	Fixture.App().RequestApplicationQuit();
	CHECK(C_APP_FIXTURE::NativeMainWindowCount() == 0);
	CHECK(Fixture.Card(sEmptyId).nDeletedAtUs);
	CHECK_FALSE(Fixture.Card(sKeptId).nDeletedAtUs);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_empty_cleanup_failure_never_blocks_window_or_app_exit[window-false]
TEST_CASE("PLAN-W3-0032 a refused empty card delete never blocks the window close", "[W6-app][PLAN-W3-0032]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	const std::string sCardId = open_empty_card(Fixture, Fixture.Window(0));
	Fixture.Execute(DENY_DELETE);
	const C_DEBUG_OUTPUT_CAPTURE Debug;
	close_window(Fixture, Fixture.Window(0));
	CHECK(C_APP_FIXTURE::NativeMainWindowCount() == 0);
	CHECK_FALSE(Fixture.Card(sCardId).nDeletedAtUs);
	CHECK(Debug.Contains(L"빈 카드 정리에 실패"));
}

// 대응 원본: tests/ui/test_multiwindow.py::test_empty_cleanup_failure_never_blocks_window_or_app_exit[window-exception]
TEST_CASE("PLAN-W3-0033 a throwing empty card delete never blocks the window close", "[W6-app][PLAN-W3-0033]")
{
	C_APP_FIXTURE Fixture;
	const std::string sFirstId = Fixture.CreateDocument(u8"닫는 문서"_s, 1);
	save_window(Fixture, "window-0", sFirstId);
	save_window(Fixture, "window-1", Fixture.CreateDocument(u8"남는 문서"_s, 2));
	Fixture.Start();
	C_MAIN& Window = window_of(Fixture, sFirstId);
	const std::string sCardId = open_empty_card(Fixture, Window);
	Window.DocumentPage().SetCleanupObserver([]() { throw std::runtime_error("injected delete failure"); });
	const C_DEBUG_OUTPUT_CAPTURE Debug;
	close_window(Fixture, Window);
	CHECK(C_APP_FIXTURE::NativeMainWindowCount() == 1);
	CHECK_FALSE(Fixture.Card(sCardId).nDeletedAtUs);
	CHECK(Debug.Contains(L"빈 카드 정리 중 예외"));
}

// 대응 원본: tests/ui/test_multiwindow.py::test_window_close_continues_when_page_cleanup_entrypoint_raises
TEST_CASE("PLAN-W3-0036 the last window closes when empty card cleanup raises", "[W6-app][PLAN-W3-0036]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	const std::string sCardId = open_empty_card(Fixture, Fixture.Window(0));
	Fixture.Window(0).DocumentPage().SetCleanupObserver([]() { throw std::runtime_error("injected"); });
	close_window(Fixture, Fixture.Window(0));
	CHECK(C_APP_FIXTURE::NativeMainWindowCount() == 0);
	CHECK_FALSE(Fixture.Card(sCardId).nDeletedAtUs);
}

// 대응 원본: 없음. 원본 closeEvent 의 "작업 상태 저장 실패" 상자를 직접 보는 파이썬 시험이 없다.
// pytest node ID 는 존재하지 않는다.
TEST_CASE("a failed state save on close shows an error box and keeps the window", "[W6-app]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	Fixture.Execute("CREATE TRIGGER deny_insert BEFORE INSERT ON workspace_windows "
		"BEGIN SELECT RAISE(ABORT, 'denied'); END");
	Fixture.Execute("CREATE TRIGGER deny_update BEFORE UPDATE ON workspace_windows "
		"BEGIN SELECT RAISE(ABORT, 'denied'); END");
	close_window(Fixture, Fixture.Window(0));
	REQUIRE(Fixture.App().Windows().size() == 1);
	REQUIRE(Fixture.Messages.size() == 1);
	CHECK(Fixture.Messages[0].sTitle == L"작업 상태 저장 실패");
	CHECK_FALSE(Fixture.Messages[0].sText.empty());
}

// 대응 원본: 없음. 결선 상자(MessageBoxW)는 네이티브 고유다. pytest node ID 는 존재하지 않는다.
TEST_CASE("the production recovery box maps its three buttons to the three choices", "[W6-app]")
{
	CHECK(ask_production(IDYES) == E_CHOICE::Recover);
	CHECK(ask_production(IDNO) == E_CHOICE::Discard);
	CHECK(ask_production(IDCANCEL) == E_CHOICE::Later);
}
