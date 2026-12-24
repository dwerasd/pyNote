// W6 [W6-empty-surface] - 카드 없는 편집면의 NEW 초안 보호·복원과 빈 카드 정리를 실제 CApplication +
// C_MAIN 위에서 본다. 원본은 ui/editor/card_editor.py 와 tests/ui/test_single_editor_surface.py·
// test_immediate_paste_and_composer_draft.py·test_main_window_integration.py 다. 실입력은 만들지
// 않고 자기 시험 창에 메시지를 보낸다.
#include <catch_amalgamated.hpp>

#include "CCardList.h"
#include "CTextEditor.h"
#include "pynote/harness/app_fixture.h"

#include "Resource.h"
#include "pynote/core/application/card_service.h"
#include "pynote/core/application/draft_coordinator.h"
#include "pynote/core/application/save_coordinator.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/win32_harness.h"

#include <imm.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::C_DEBUG_OUTPUT_CAPTURE;
	using pynote::harness::send_message;
	using pynote::harness::literals::operator""_s;
	using E_LEAVE = C_DOCUMENT_PAGE::E_LEAVE_CHOICE;
	using E_RESULT = app::E_LEAVE_RESULT;

	// 첫 입력의 카드 생성을 막아 글을 카드 없는 편집면에 남긴다.
	constexpr const char* DENY_CARD =
		"CREATE TRIGGER deny_card BEFORE INSERT ON cards BEGIN SELECT RAISE(ABORT, 'deny'); END";
	constexpr const char* DENY_DRAFT =
		"CREATE TRIGGER deny_draft BEFORE INSERT ON drafts BEGIN SELECT RAISE(ABORT, 'deny'); END";
	constexpr const char* DENY_SAVE =
		"CREATE TRIGGER deny_save BEFORE UPDATE OF body ON cards BEGIN SELECT RAISE(ABORT, 'deny'); END";

	// 앱 창 하나가 문서 하나를 연 상태다.
	class C_SURFACE
	{
	public:
		using Seed_t = std::function<void(C_APP_FIXTURE&, const std::string&)>;

		explicit C_SURFACE(const std::vector<std::string>& _Bodies = {}, const Seed_t& _Seed = {})
		{
			sDocumentId = App.CreateDocument(u8"빈 편집면 문서"_s, 1);
			for (const std::string& sBody : _Bodies) { Cards.push_back(App.CreateCard(sDocumentId, sBody)); }
			if (_Seed) { _Seed(App, sDocumentId); }
			App.WithDatabase([this](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
				{
					domain::S_WORKSPACE_WINDOW Saved;
					REQUIRE(_Repositories.SaveWorkspaceWindow("window-0", { sDocumentId }, sDocumentId,
						&Saved) == storage::E_REPO_RESULT::Ok);
				});
			App.OnAskRecovery = [this](const app::S_DRAFT_RECOVERY_CANDIDATE&, C_DOCUMENT_PAGE::E_RECOVERY_CONTEXT)
				{
					++nRecoveryAsks;
					return(app::E_DRAFT_DISPOSITION::Later);
				};
			App.Start();
		}

		C_MAIN& Window() { return(App.Window(0)); }
		C_DOCUMENT_PAGE& Page() { return(this->Window().DocumentPage()); }
		C_CARD_LIST& List() { return(this->Page().CardList()); }
		HWND Editor() { return(this->Page().EditorHwnd()); }
		std::wstring Text() { return(this->Page().Editor().PlainText()); }
		std::size_t Cursor() { return(this->Page().Editor().CursorPosition()); }
		std::optional<std::string> CardId() { return(this->Page().EditorCardId()); }
		void Type(const std::wstring& _sText) { C_APP_FIXTURE::Type(this->Window(), _sText); }

		void ClearText()
		{
			send_message(this->Editor(), EM_SETSEL, 0, -1);
			send_message(this->Editor(), WM_CLEAR, 0, 0);
		}

		// 원본 setPlainText 자리 - 전부 고른 뒤 친다.
		void Replace(const std::wstring& _sText)
		{
			send_message(this->Editor(), EM_SETSEL, 0, -1);
			this->Type(_sText);
		}

		// 종료는 UI 상태를 적지 않으므로 다시 뜬 편집면은 카드 없이 선다(원본의 새 DocumentPage).
		void Restart()
		{
			App.Stop();
			App.Start();
		}

		void Click(POINT _Point)
		{
			const HWND hList = this->Page().CardListHwnd();
			send_message(hList, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(_Point.x, _Point.y));
			send_message(hList, WM_LBUTTONUP, 0, MAKELPARAM(_Point.x, _Point.y));
			C_APP_FIXTURE::Pump();
		}

		void ClickCard(const std::string& _sCardId)
		{
			const auto nRow = this->List().Projection()->RowForCard(_sCardId);
			REQUIRE(nRow);
			const S_DIP_RECT Row = this->List().RowRectDip(*nRow);
			const int nDpi = static_cast<int>(::GetDpiForWindow(this->Page().CardListHwnd()));
			this->Click(POINT{ ::MulDiv(Row.nLeft + Row.nWidth / 2, nDpi, USER_DEFAULT_SCREEN_DPI),
				::MulDiv(Row.nTop + Row.nHeight / 2, nDpi, USER_DEFAULT_SCREEN_DPI) });
		}

		void ClickEmptyArea()
		{
			RECT Client{};
			REQUIRE(::GetClientRect(this->Page().CardListHwnd(), &Client) != FALSE);
			this->Click(POINT{ Client.right - 8, Client.bottom - 8 });
		}

		std::vector<domain::S_CARD> StoredCards()
		{
			std::vector<domain::S_CARD> Result;
			REQUIRE(App.App().Repositories().ListCards(sDocumentId, &Result) == storage::E_REPO_RESULT::Ok);
			return(Result);
		}

		std::vector<domain::S_DRAFT> NewDrafts()
		{
			std::vector<domain::S_DRAFT> Result;
			for (const domain::S_DRAFT& Draft : App.Drafts(sDocumentId))
			{
				if (Draft.eDraftKind == domain::E_DRAFT_KIND::New) { Result.push_back(Draft); }
			}
			return(Result);
		}

		std::optional<domain::S_DRAFT> CardDraft(const std::string& _sCardId)
		{
			for (const domain::S_DRAFT& Draft : App.Drafts(sDocumentId))
			{
				if (Draft.sCardId == _sCardId) { return(Draft); }
			}
			return(std::nullopt);
		}

		bool Deleted(const std::string& _sCardId) { return(App.Card(_sCardId).nDeletedAtUs.has_value()); }

		std::size_t DeleteEvents(const std::string& _sCardId)
		{
			std::vector<domain::S_EDIT_EVENT> Events;
			REQUIRE(App.App().Repositories().ListEvents(sDocumentId, &Events) == storage::E_REPO_RESULT::Ok);
			return(static_cast<std::size_t>(std::count_if(Events.begin(), Events.end(),
				[&_sCardId](const domain::S_EDIT_EVENT& _Event)
				{
					return(_Event.sCardId == _sCardId && _Event.eEventType == domain::E_EVENT_TYPE::Delete);
				})));
		}

		// 원본 _save_empty_connected_card: 카드를 만들고 본문을 비워 저장한다.
		std::string EmptyCard()
		{
			this->Type(L"지울 본문");
			const auto sCardId = this->CardId();
			REQUIRE(sCardId);
			this->ClearText();
			REQUIRE(this->Page().Save());
			const domain::S_CARD Card = App.Card(*sCardId);
			REQUIRE(Card.sBody.empty());
			REQUIRE_FALSE(Card.nDeletedAtUs);
			REQUIRE_FALSE(this->Page().HasDirtySession());
			return(*sCardId);
		}

		// 다른 편집 주체의 확정 - 같은 저장 서비스로 새 리비전을 만든다.
		void CommitElsewhere(const std::string& _sCardId, const std::string& _sBody)
		{
			auto& Drafts = App.App().DraftCoordinator();
			const auto Opened = Drafts.OpenCard(App.Card(_sCardId));
			REQUIRE(Opened.Session);
			const std::string sDraftId = Opened.Session->sDraftId;
			REQUIRE(Drafts.UpdateSession(sDraftId, _sBody, 0).eOutcome == app::E_DRAFT_OUTCOME::Ok);
			REQUIRE(App.App().SaveCoordinator().Save(sDraftId).eOutcome == app::E_SAVE_OUTCOME::Saved);
			Drafts.ReleaseSession(sDraftId);
		}

		C_APP_FIXTURE App;
		std::string sDocumentId;
		std::vector<std::string> Cards;
		int nRecoveryAsks{ 0 };
	};

	// 조합 문자열을 주입하는 IME 대역이다. 확정 요청(ImmNotifyIME)은 보내지 않게 막는다.
	class C_IME
	{
	public:
		explicit C_IME(C_MAIN& _Window)
			: m_hEditor(_Window.DocumentPage().EditorHwnd()), m_pComposition(std::make_shared<std::wstring>())
		{
			C_TEXT_EDITOR& Editor = _Window.DocumentPage().Editor();
			Editor.SetImeReader([pComposition = m_pComposition](HWND, LPARAM _lParam, auto* _pSnapshot) -> bool
				{
					if ((_lParam & GCS_COMPSTR) != 0) { _pSnapshot->sComposition = *pComposition; }
					if ((_lParam & GCS_CURSORPOS) != 0) { _pSnapshot->nCompositionCursor = 1; }
					return(true);
				});
			Editor.SetImeNotifier([](HWND, DWORD) {});
		}

		void Preedit(const std::wstring& _sText)
		{
			*m_pComposition = _sText;
			send_message(m_hEditor, WM_IME_STARTCOMPOSITION, 0, 0);
			send_message(m_hEditor, WM_IME_COMPOSITION, 0, GCS_COMPSTR | GCS_CURSORPOS);
		}

		// 원본의 빈 QInputMethodEvent - 조합 글자를 버린다.
		void Cancel()
		{
			send_message(m_hEditor, WM_IME_COMPOSITION, 0, 0);
			send_message(m_hEditor, WM_IME_ENDCOMPOSITION, 0, 0);
		}

	private:
		HWND m_hEditor;
		std::shared_ptr<std::wstring> m_pComposition;
	};

	// ---- 빈 카드 정리: 닫기 경로 ----
	enum class E_CLOSE_PATH { Escape, EmptyClick, Cancel, MouseBack };

	void check_close_path(E_CLOSE_PATH _ePath)
	{
		C_SURFACE S;
		const std::string sEmpty = S.EmptyCard();
		switch (_ePath)
		{
		case E_CLOSE_PATH::Escape:
			send_message(S.Window().m_hWnd, WM_COMMAND, MAKEWPARAM(IDM_BACK, 0), 0);
			break;
		case E_CLOSE_PATH::EmptyClick: S.ClickEmptyArea(); break;
		case E_CLOSE_PATH::Cancel: send_message(S.Page().CancelButtonHwnd(), BM_CLICK, 0, 0); break;
		case E_CLOSE_PATH::MouseBack:
			send_message(S.Editor(), WM_XBUTTONDOWN, MAKEWPARAM(MK_XBUTTON1, XBUTTON1), MAKELPARAM(5, 5));
			break;
		}
		C_APP_FIXTURE::Pump();
		CHECK(S.Deleted(sEmpty));
		CHECK(S.DeleteEvents(sEmpty) == 1);
		CHECK(S.List().RowCount() == 0);
		CHECK(S.Text().empty());
		CHECK_FALSE(S.Page().HasSession());
		CHECK(::GetFocus() == S.Editor());
		CHECK(C_APP_FIXTURE::StatusText(S.Window()).find(L"0개 카드 · 0자 · 모든 변경 저장됨") !=
			std::wstring::npos);
	}

	// ---- 더티 저장 실패는 정리하지 않는다 ----
	void check_dirty_save_failure(bool _bConflict, bool _bDiscard)
	{
		C_SURFACE S;
		const std::string sEmpty = S.EmptyCard();
		if (_bConflict)
		{
			// 확정 본문은 빈 채로 두고 확정 리비전만 앞서게 한다.
			S.CommitElsewhere(sEmpty, "x");
			S.CommitElsewhere(sEmpty, "");
		}
		else { S.App.Execute(DENY_SAVE); }
		const std::wstring sDraftText = L"저장 실패 뒤에도 보존할 본문";
		S.Replace(sDraftText);
		REQUIRE(S.Page().HasDirtySession());
		S.App.LeaveChoice = _bDiscard ? E_LEAVE::Discard : E_LEAVE::Cancel;

		const E_RESULT eResult = S.Page().CloseEditor();

		CHECK(S.App.nLeaveAsks == 1);
		CHECK_FALSE(S.Deleted(sEmpty));
		CHECK(S.App.Card(sEmpty).sBody.empty());
		CHECK(S.DeleteEvents(sEmpty) == 0);
		if (_bDiscard)
		{
			CHECK(eResult != E_RESULT::Denied);
			CHECK_FALSE(S.Page().HasSession());
		}
		else
		{
			CHECK(eResult == E_RESULT::Denied);
			CHECK(S.Page().HasDirtySession());
			CHECK(S.CardId() == sEmpty);
			CHECK(S.Text() == sDraftText);
		}
	}

	// ---- 정리 실패는 이탈을 막지 않는다 ----
	enum class E_LEAVE_PATH { Switch, Close, QuietExit };

	void check_cleanup_failure(E_LEAVE_PATH _ePath, bool _bException)
	{
		C_SURFACE S({ u8"전환 대상"_s });
		const std::string sEmpty = S.EmptyCard();
		if (_bException)
		{
			S.Page().SetCleanupObserver([]() { throw std::runtime_error("injected cleanup"); });
		}
		else
		{
			S.App.Execute("CREATE TRIGGER deny_delete BEFORE UPDATE OF deleted_at_us ON cards "
				"BEGIN SELECT RAISE(ABORT, 'deny'); END");
		}
		C_DEBUG_OUTPUT_CAPTURE Debug;
		switch (_ePath)
		{
		case E_LEAVE_PATH::Switch:
			REQUIRE(S.Page().OpenCard(S.Cards[0]));
			CHECK(S.CardId() == S.Cards[0]);
			break;
		case E_LEAVE_PATH::Close:
			REQUIRE(S.Page().CloseEditor() != E_RESULT::Denied);
			CHECK_FALSE(S.Page().HasSession());
			break;
		case E_LEAVE_PATH::QuietExit:
			REQUIRE(S.Page().ResumeRecoveryCard(S.Cards[0]));
			CHECK(S.CardId() == S.Cards[0]);
			break;
		}
		CHECK_FALSE(S.Deleted(sEmpty));
		CHECK(S.DeleteEvents(sEmpty) == 0);
		CHECK(Debug.Contains(L"편집기 이탈을 계속합니다"));
	}

	// ---- 앱 주도 전환의 보호 실패 ----
	void check_protection_failure(bool _bIme)
	{
		C_SURFACE S({ u8"보호 실패 첫 카드"_s, u8"보호 실패 둘째 카드"_s });
		REQUIRE(S.Page().OpenCard(S.Cards[0]));
		const std::wstring sText = L"보호 실패 직전 본문";
		S.Replace(sText);
		const std::size_t nRevisions = S.App.RevisionCount(S.Cards[0]);
		std::optional<C_IME> Ime;
		if (_bIme)
		{
			Ime.emplace(S.Window());
			Ime->Preedit(L"ㅎ");
			REQUIRE(S.Page().Editor().IsComposing());
		}
		else { S.App.Execute(DENY_DRAFT); }

		CHECK_FALSE(S.Page().ResumeRecoveryCard(S.Cards[1]));

		CHECK(S.CardId() == S.Cards[0]);
		CHECK(S.Text() == sText);
		CHECK(S.Page().HasDirtySession());
		CHECK(S.App.RevisionCount(S.Cards[0]) == nRevisions);
		CHECK(S.App.Messages.empty());
		if (Ime) { Ime->Cancel(); }
	}
}

// 대응 원본: tests/ui/test_immediate_paste_and_composer_draft.py::test_failed_creation_new_draft_restores_without_recovery_dialog
TEST_CASE("PLAN-W6-0041 a failed creation comes back as the new draft without a recovery question", "[W6-app][PLAN-W6-0041][WTL-CAP-NC-003]")
{
	C_SURFACE S;
	S.App.Execute(DENY_CARD);
	const std::wstring sBody = L"생성 실패 뒤 복원할 NEW 초안 😀";
	S.Type(sBody);
	REQUIRE(S.Page().Protect());
	CHECK(S.StoredCards().empty());

	S.Restart();

	CHECK(S.Text() == sBody);
	CHECK(S.Cursor() == sBody.size());
	CHECK_FALSE(S.Page().HasSession());
	CHECK(S.nRecoveryAsks == 0);
	CHECK(S.StoredCards().empty());
}

// 대응 원본: tests/ui/test_immediate_paste_and_composer_draft.py::test_window_close_protects_unconnected_text_without_confirmation
TEST_CASE("PLAN-W6-0042 window close protects unconnected text without confirmation", "[W6-app][PLAN-W6-0042]")
{
	C_SURFACE S;
	S.App.Execute(DENY_CARD);
	S.Type(L"카드 없는 보호 본문");
	const HWND hWindow = S.Window().m_hWnd;

	send_message(hWindow, WM_CLOSE, 0, 0);
	C_APP_FIXTURE::Pump();

	REQUIRE_FALSE(::IsWindow(hWindow));
	CHECK(S.App.nLeaveAsks == 0);
	S.App.Stop();
	S.App.WithDatabase([&S](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
		{
			std::vector<domain::S_DRAFT> Drafts;
			REQUIRE(_Repositories.ListDrafts(S.sDocumentId, &Drafts) == storage::E_REPO_RESULT::Ok);
			REQUIRE(Drafts.size() == 1);
			CHECK(Drafts[0].eDraftKind == domain::E_DRAFT_KIND::New);
			CHECK(Drafts[0].sDraftText == u8"카드 없는 보호 본문"_s);
		});
}

// 대응 원본: tests/ui/test_immediate_paste_and_composer_draft.py::test_preedit_replacing_selection_keeps_new_session_and_stored_draft
TEST_CASE("PLAN-W6-0044 a preedit over a selection keeps the new draft and its stored row", "[W6-app][PLAN-W6-0044]")
{
	C_SURFACE S;
	S.App.Execute(DENY_CARD);
	S.Type(L"기존 NEW 초안");
	REQUIRE(S.Page().Protect());
	const auto Stored = S.NewDrafts();
	REQUIRE(Stored.size() == 1);
	C_IME Ime(S.Window());

	send_message(S.Editor(), EM_SETSEL, 0, -1);
	Ime.Preedit(L"ㅎ");
	REQUIRE(S.Page().Editor().IsComposing());

	const auto Kept = S.NewDrafts();
	REQUIRE(Kept.size() == 1);
	CHECK(Kept[0].sId == Stored[0].sId);
	CHECK(Kept[0].sDraftText == u8"기존 NEW 초안"_s);
	CHECK(S.Page().CanLeave() == E_RESULT::Denied);
	Ime.Cancel();
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_app_driven_card_switch_protects_latest_widget_without_revision
TEST_CASE("PLAN-W6-0061 an app driven card switch protects the latest text and cursor without a revision", "[W6-app][PLAN-W6-0061]")
{
	C_SURFACE S({ u8"앱 주도 첫 카드"_s, u8"앱 주도 둘째 카드"_s });
	REQUIRE(S.Page().OpenCard(S.Cards[0]));
	S.Replace(L"교체 직전 최신 위젯 본문");
	send_message(S.Editor(), EM_SETSEL, 3, 3);
	REQUIRE(S.Page().Protect());
	send_message(S.Editor(), EM_SETSEL, 7, 7);
	const std::size_t nRevisions = S.App.RevisionCount(S.Cards[0]);

	REQUIRE(S.Page().ResumeRecoveryCard(S.Cards[1]));

	const auto Draft = S.CardDraft(S.Cards[0]);
	REQUIRE(Draft);
	CHECK(Draft->sDraftText == u8"교체 직전 최신 위젯 본문"_s);
	CHECK(Draft->nCursorPositionQchar == 7);
	CHECK(S.App.RevisionCount(S.Cards[0]) == nRevisions);
	CHECK(S.CardId() == S.Cards[1]);
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_app_driven_card_switch_keeps_session_when_protection_fails[false]
TEST_CASE("PLAN-W6-0062 an app driven switch keeps the session when protection fails", "[W6-app][PLAN-W6-0062]")
{
	check_protection_failure(false);
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_app_driven_card_switch_keeps_session_when_protection_fails[ime]
TEST_CASE("PLAN-W6-0064 an app driven switch keeps the session while composing", "[W6-app][PLAN-W6-0064]")
{
	check_protection_failure(true);
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_user_card_switch_still_auto_saves_while_app_driven_switch_detaches
TEST_CASE("PLAN-W6-0065 a user switch auto saves and an app driven switch only detaches", "[W6-app][PLAN-W6-0065]")
{
	C_SURFACE S({ u8"사용자 첫 카드"_s, u8"사용자 둘째 카드"_s });
	REQUIRE(S.Page().OpenCard(S.Cards[0]));
	S.Replace(L"사용자 카드 전환 자동 저장 본문");
	const std::size_t nFirst = S.App.RevisionCount(S.Cards[0]);

	REQUIRE(S.Page().OpenCard(S.Cards[1]));

	CHECK(S.App.Card(S.Cards[0]).sBody == u8"사용자 카드 전환 자동 저장 본문"_s);
	CHECK(S.App.RevisionCount(S.Cards[0]) == nFirst + 1);
	S.Replace(L"앱 주도 전환 보호 본문");
	const std::size_t nSecond = S.App.RevisionCount(S.Cards[1]);

	REQUIRE(S.Page().ResumeRecoveryCard(S.Cards[0]));

	CHECK(S.App.RevisionCount(S.Cards[1]) == nSecond);
	const auto Draft = S.CardDraft(S.Cards[1]);
	REQUIRE(Draft);
	CHECK(Draft->sDraftText == u8"앱 주도 전환 보호 본문"_s);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_card_cleanup_switches_to_other_card_and_is_recoverable
TEST_CASE("PLAN-W6-0115 switching away from an emptied card trashes it and it can be restored", "[W6-app][PLAN-W6-0115]")
{
	C_SURFACE S({ u8"다른 카드"_s });
	const std::string sEmpty = S.EmptyCard();

	REQUIRE(S.Page().OpenCard(S.Cards[0]));

	CHECK(S.Deleted(sEmpty));
	CHECK(S.DeleteEvents(sEmpty) == 1);
	CHECK(S.CardId() == S.Cards[0]);
	domain::S_CARD Restored;
	REQUIRE(S.App.App().CardService().RestoreCard(sEmpty, &Restored) == app::E_CARD_SERVICE_RESULT::Ok);
	CHECK_FALSE(Restored.nDeletedAtUs);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_card_cleanup_covers_every_connected_close_path[escape]
TEST_CASE("PLAN-W6-0116 Esc on an emptied card trashes it", "[W6-app][PLAN-W6-0116]")
{
	check_close_path(E_CLOSE_PATH::Escape);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_card_cleanup_covers_every_connected_close_path[empty-click]
TEST_CASE("PLAN-W6-0117 an empty list area click on an emptied card trashes it", "[W6-app][PLAN-W6-0117]")
{
	check_close_path(E_CLOSE_PATH::EmptyClick);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_card_cleanup_covers_every_connected_close_path[cancel]
TEST_CASE("PLAN-W6-0118 the cancel button on an emptied card trashes it", "[W6-app][PLAN-W6-0118]")
{
	check_close_path(E_CLOSE_PATH::Cancel);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_card_cleanup_covers_every_connected_close_path[mouse-back]
TEST_CASE("PLAN-W6-0119 the mouse back button on an emptied card trashes it", "[W6-app][PLAN-W6-0119]")
{
	check_close_path(E_CLOSE_PATH::MouseBack);
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_existing_extended_whitespace_card_survives_reopen_then_clean_exit_deletes
TEST_CASE("PLAN-W6-0036 an extended whitespace card survives a restart and a clean close trashes it", "[W6-app][PLAN-W6-0036]")
{
	const std::string sBody = "\v\f";
	const std::string sCardId = "existing-whitespace-card";
	// 서비스는 공백 본문을 거부한다 - 원본처럼 저장소에 바로 만든다.
	C_SURFACE S({}, [&](C_APP_FIXTURE& _App, const std::string& _sDocumentId)
		{
			domain::S_NEW_CAPTURE_OPERATION Operation;
			Operation.sId = "existing-whitespace-operation";
			Operation.sDocumentId = _sDocumentId;
			Operation.eSource = domain::E_CAPTURE_OPERATION_SOURCE::Typing;
			Operation.eSplitPolicy = domain::E_SPLIT_POLICY::Keep;
			Operation.nCreatedAtUs = 2000;
			domain::S_NEW_CARD Card;
			Card.sId = sCardId;
			Card.sRevisionId = "existing-whitespace-revision";
			Card.sEventId = "existing-whitespace-event";
			Card.nPositionKey = 1024;
			Card.sBody = sBody;
			Card.eCardSource = domain::E_CARD_SOURCE::Typing;
			Card.eEventSource = domain::E_EVENT_SOURCE::Typing;
			Card.eRevisionSource = domain::E_REVISION_SOURCE::Edit;
			Card.nCreatedAtUs = 2000;
			_App.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
				{
					std::vector<domain::S_CARD> Created;
					REQUIRE(_Repositories.CreateCards(Operation, { Card }, &Created) == storage::E_REPO_RESULT::Ok);
				});
		});
	S.Restart();
	REQUIRE(S.App.Card(sCardId).sBody == sBody);
	REQUIRE_FALSE(S.Deleted(sCardId));

	REQUIRE(S.Page().OpenCard(sCardId));
	REQUIRE_FALSE(S.Page().HasDirtySession());
	REQUIRE(S.Page().CloseEditor() != E_RESULT::Denied);

	CHECK(S.Deleted(sCardId));
	CHECK(S.App.Card(sCardId).sBody == sBody);
	CHECK(S.DeleteEvents(sCardId) == 1);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_quiet_detach_cleans_empty_card
TEST_CASE("PLAN-W6-0121 a quiet detach trashes an emptied card", "[W6-app][PLAN-W6-0121]")
{
	C_SURFACE S({ u8"다른 카드"_s });
	const std::string sEmpty = S.EmptyCard();

	REQUIRE(S.Page().ResumeRecoveryCard(S.Cards[0]));

	CHECK(S.Deleted(sEmpty));
	CHECK(S.DeleteEvents(sEmpty) == 1);
	CHECK(S.CardId() == S.Cards[0]);
}

// 대응 원본: 없음. 원본 _cleanup_empty_card 의 session.dirty 조건이다. pytest node ID 는 존재하지 않는다.
TEST_CASE("W6 a quiet detach keeps an emptied card that holds unsaved text", "[W6-app]")
{
	C_SURFACE S({ u8"다른 카드"_s });
	const std::string sEmpty = S.EmptyCard();
	S.Type(L"아직 저장 전");
	REQUIRE(S.Page().HasDirtySession());

	REQUIRE(S.Page().ResumeRecoveryCard(S.Cards[0]));

	CHECK_FALSE(S.Deleted(sEmpty));
	CHECK(S.DeleteEvents(sEmpty) == 0);
	const auto Draft = S.CardDraft(sEmpty);
	REQUIRE(Draft);
	CHECK(Draft->sDraftText == u8"아직 저장 전"_s);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_card_cleanup_refreshes_consumers_once
TEST_CASE("PLAN-W6-0122 empty card cleanup notifies the consumers once", "[W6-app][PLAN-W6-0122]")
{
	C_SURFACE S;
	const std::string sEmpty = S.EmptyCard();
	int nChanges = 0;
	S.Page().SetChangeNotifier([&nChanges]() { ++nChanges; });

	REQUIRE(S.Page().CloseEditor() != E_RESULT::Denied);

	CHECK(S.Deleted(sEmpty));
	CHECK(S.List().RowCount() == 0);
	CHECK(nChanges == 1);
	CHECK_FALSE(S.Page().HasSession());
	CHECK(S.Text().empty());
	S.Page().SetChangeNotifier({});
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_first_input_delete_leave_keeps_capture_sequence_gap
TEST_CASE("PLAN-W6-0123 a trashed first input keeps its capture sequence number", "[W6-app][PLAN-W6-0123]")
{
	C_SURFACE S;
	S.Type(L"A");
	const auto sFirst = S.CardId();
	REQUIRE(sFirst);
	S.ClearText();

	REQUIRE(S.Page().CloseEditor() != E_RESULT::Denied);

	CHECK(S.Deleted(*sFirst));
	CHECK(S.App.RevisionCount(*sFirst) == 2);
	CHECK(S.DeleteEvents(*sFirst) == 1);
	S.Type(L"B");
	const auto sSecond = S.CardId();
	REQUIRE(sSecond);
	CHECK(S.App.Card(*sFirst).nCaptureSeq == 1);
	CHECK(S.App.Card(*sSecond).nCaptureSeq == 2);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_cleanup_reads_committed_body_instead_of_widget
TEST_CASE("PLAN-W6-0124 cleanup reads the committed body instead of the widget", "[W6-app][PLAN-W6-0124]")
{
	C_SURFACE S;
	S.Type(L"DB에는 남는 본문");
	const auto sCardId = S.CardId();
	REQUIRE(sCardId);
	REQUIRE(S.Page().Save());
	// 원본의 _loading 중 clear - 통지 없이 위젯만 비운다.
	S.Page().Editor().LoadText(L"", 0);
	REQUIRE(S.Text().empty());
	REQUIRE_FALSE(S.Page().HasDirtySession());

	REQUIRE(S.Page().CloseEditor() != E_RESULT::Denied);

	CHECK(S.App.Card(*sCardId).sBody == u8"DB에는 남는 본문"_s);
	CHECK_FALSE(S.Deleted(*sCardId));
	CHECK(S.DeleteEvents(*sCardId) == 0);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_cleanup_rejects_concurrent_nonempty_commit_before_delete
TEST_CASE("PLAN-W6-0125 cleanup is refused when a nonempty commit lands before the delete", "[W6-app][PLAN-W6-0125][WTL-CAP-FI-100][WTL-CAP-NC-034]")
{
	C_SURFACE S({ u8"전환 대상"_s });
	const std::string sEmpty = S.EmptyCard();
	int nCalls = 0;
	S.Page().SetCleanupObserver([&]()
		{
			++nCalls;
			S.CommitElsewhere(sEmpty, u8"정리 직전 경쟁 저장"_s);
		});

	REQUIRE(S.Page().OpenCard(S.Cards[0]));

	CHECK(nCalls == 1);
	CHECK(S.App.Card(sEmpty).sBody == u8"정리 직전 경쟁 저장"_s);
	CHECK_FALSE(S.Deleted(sEmpty));
	CHECK(S.DeleteEvents(sEmpty) == 0);
	CHECK(S.CardId() == S.Cards[0]);
	S.Page().SetCleanupObserver({});
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_cleanup_skips_nonempty_history_ime_and_removed_cards
TEST_CASE("PLAN-W6-0126 cleanup skips nonempty, history view, composing and removed cards", "[W6-app][PLAN-W6-0126]")
{
	C_SURFACE S;
	S.Type(L"비어 있지 않음");
	const auto sNonempty = S.CardId();
	REQUIRE(sNonempty);
	REQUIRE(S.Page().CloseEditor() != E_RESULT::Denied);
	CHECK_FALSE(S.Deleted(*sNonempty));

	const std::string sEmpty = S.EmptyCard();
	S.Page().ShowHistory();
	S.Page().FocusEditor();
	CHECK(S.CardId() == sEmpty);
	CHECK(S.DeleteEvents(sEmpty) == 0);

	C_IME Ime(S.Window());
	Ime.Preedit(L"ㅎ");
	CHECK(S.Page().CloseEditor() == E_RESULT::Denied);
	CHECK_FALSE(S.Deleted(sEmpty));
	CHECK(S.DeleteEvents(sEmpty) == 0);
	Ime.Cancel();

	REQUIRE(S.Page().DeleteCards({ sEmpty }));
	CHECK(S.Deleted(sEmpty));
	CHECK(S.DeleteEvents(sEmpty) == 1);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_dirty_save_failure_never_cleans_empty_card[discard-conflict_return]
TEST_CASE("PLAN-W6-0127 discard after a save conflict never trashes the card", "[W6-app][PLAN-W6-0127]")
{
	check_dirty_save_failure(true, true);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_dirty_save_failure_never_cleans_empty_card[discard-exception]
TEST_CASE("PLAN-W6-0128 discard after a failed save never trashes the card", "[W6-app][PLAN-W6-0128]")
{
	check_dirty_save_failure(false, true);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_dirty_save_failure_never_cleans_empty_card[keep-editing-conflict_return]
TEST_CASE("PLAN-W6-0129 keep editing after a save conflict never trashes the card", "[W6-app][PLAN-W6-0129]")
{
	check_dirty_save_failure(true, false);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_dirty_save_failure_never_cleans_empty_card[keep-editing-exception]
TEST_CASE("PLAN-W6-0130 keep editing after a failed save never trashes the card", "[W6-app][PLAN-W6-0130]")
{
	check_dirty_save_failure(false, false);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_cleanup_failure_never_blocks_leave[switch-false]
TEST_CASE("PLAN-W6-0131 a refused cleanup does not block a card switch", "[W6-app][PLAN-W6-0131]")
{
	check_cleanup_failure(E_LEAVE_PATH::Switch, false);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_cleanup_failure_never_blocks_leave[switch-exception]
TEST_CASE("PLAN-W6-0132 a throwing cleanup does not block a card switch", "[W6-app][PLAN-W6-0132]")
{
	check_cleanup_failure(E_LEAVE_PATH::Switch, true);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_cleanup_failure_never_blocks_leave[close-false]
TEST_CASE("PLAN-W6-0133 a refused cleanup does not block closing the editor", "[W6-app][PLAN-W6-0133]")
{
	check_cleanup_failure(E_LEAVE_PATH::Close, false);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_cleanup_failure_never_blocks_leave[close-exception]
TEST_CASE("PLAN-W6-0134 a throwing cleanup does not block closing the editor", "[W6-app][PLAN-W6-0134]")
{
	check_cleanup_failure(E_LEAVE_PATH::Close, true);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_cleanup_failure_never_blocks_leave[quiet-exit-false]
TEST_CASE("PLAN-W6-0135 a refused cleanup does not block a quiet detach", "[W6-app][PLAN-W6-0135]")
{
	check_cleanup_failure(E_LEAVE_PATH::QuietExit, false);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_cleanup_failure_never_blocks_leave[quiet-exit-exception]
TEST_CASE("PLAN-W6-0136 a throwing cleanup does not block a quiet detach", "[W6-app][PLAN-W6-0136]")
{
	check_cleanup_failure(E_LEAVE_PATH::QuietExit, true);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_successful_creation_discards_new_backing
TEST_CASE("PLAN-W6-0137 a successful creation discards the new draft", "[W6-app][PLAN-W6-0137]")
{
	C_SURFACE S;
	// 공백은 카드를 만들지 않는다 - 저장된 NEW 행을 먼저 만든다.
	S.Type(L" ");
	REQUIRE(S.Page().Protect());
	REQUIRE(S.NewDrafts().size() == 1);

	S.Type(L"성공 본문");

	REQUIRE(S.Page().HasSession());
	CHECK(S.NewDrafts().empty());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_new_backing_is_reopened_after_connected_card_close
TEST_CASE("PLAN-W6-0138 closing a connected card opens a new draft that protects later text", "[W6-app][PLAN-W6-0138]")
{
	C_SURFACE S;
	S.Type(L" ");
	REQUIRE(S.Page().Protect());
	const auto First = S.NewDrafts();
	REQUIRE(First.size() == 1);
	S.Type(L"연결 카드");
	REQUIRE(S.Page().HasSession());
	REQUIRE(S.Page().CloseEditor() != E_RESULT::Denied);
	S.App.Execute(DENY_CARD);

	S.Type(L"실패 뒤 보호");
	REQUIRE(S.Page().Protect());

	const auto Second = S.NewDrafts();
	REQUIRE(Second.size() == 1);
	CHECK(Second[0].sId != First[0].sId);
	S.Restart();
	CHECK(S.Text() == L"실패 뒤 보호");
	CHECK_FALSE(S.Page().HasSession());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_connected_to_empty_refuses_when_new_backing_open_fails
TEST_CASE("PLAN-W6-0139 the connected card stays when the new draft cannot be opened", "[W6-app][PLAN-W6-0139]")
{
	C_SURFACE S;
	S.Type(L"연결 유지");
	const auto sCardId = S.CardId();
	REQUIRE(sCardId);
	REQUIRE(S.Page().Save());
	// 해시가 틀린 NEW 행은 NEW 초안 열기를 거부시킨다.
	S.App.Execute("INSERT INTO drafts(id, document_id, card_id, draft_kind, base_revision_id, draft_text, "
		"draft_hash, cursor_position_qchar, updated_at_us) VALUES ('broken-new', '" + S.sDocumentId +
		"', NULL, 'new', NULL, 'x', 'wrong', 0, 1)");

	CHECK(S.Page().CloseEditor() == E_RESULT::Denied);

	CHECK(S.CardId() == sCardId);
	CHECK(S.Text() == L"연결 유지");
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_new_draft_discard_failure_preserves_bounded_duplicate_contract
TEST_CASE("PLAN-W6-0140 a failed new draft discard leaves one bounded duplicate", "[W6-app][PLAN-W6-0140]")
{
	C_SURFACE S;
	S.Type(L" ");
	REQUIRE(S.Page().Protect());
	S.App.Execute("CREATE TRIGGER keep_new BEFORE DELETE ON drafts WHEN OLD.draft_kind = 'new' "
		"BEGIN SELECT RAISE(ABORT, 'deny'); END");

	S.Type(L"A");

	auto Cards = S.StoredCards();
	REQUIRE(Cards.size() == 1);
	CHECK(Cards[0].sBody == " A");
	CHECK(S.CardId() == Cards[0].sId);
	REQUIRE(S.NewDrafts().size() == 1);
	CHECK(S.NewDrafts()[0].sDraftText == " ");

	S.Restart();
	CHECK(S.Text() == L" ");
	S.Type(L"A");

	Cards = S.StoredCards();
	REQUIRE(Cards.size() == 2);
	CHECK(Cards[0].sBody == " A");
	CHECK(Cards[1].sBody == " A");
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_multiple_new_drafts_restore_latest_and_preserve_others
TEST_CASE("PLAN-W6-0141 the latest of several new drafts is restored and the others are kept", "[W6-app][PLAN-W6-0141]")
{
	C_DEBUG_OUTPUT_CAPTURE Debug;
	C_SURFACE S({}, [](C_APP_FIXTURE& _App, const std::string& _sDocumentId)
		{
			_App.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
				{
					const std::pair<const char*, std::pair<std::string, std::int64_t>> Rows[] = {
						{ "new-a", { "older", 1000 } }, { "new-z", { "same-time-winner", 2000 } },
						{ "new-b", { "same-time-loser", 2000 } } };
					for (const auto& [sId, Body] : Rows)
					{
						domain::S_DRAFT Draft;
						Draft.sId = sId;
						Draft.sDocumentId = _sDocumentId;
						Draft.eDraftKind = domain::E_DRAFT_KIND::New;
						Draft.sDraftText = Body.first;
						Draft.sDraftHash = storage::TextHash(Body.first);
						Draft.nCursorPositionQchar = static_cast<std::int64_t>(Body.first.size());
						Draft.nUpdatedAtUs = Body.second;
						REQUIRE(_Repositories.CreateDraft(Draft) == storage::E_REPO_RESULT::Ok);
					}
				});
		});

	CHECK(S.Text() == L"same-time-winner");
	CHECK(S.NewDrafts().size() == 3);
	CHECK(S.nRecoveryAsks == 0);
	const auto Candidates = S.App.App().DraftCoordinator().RecoveryCandidates(S.sDocumentId);
	CHECK(Candidates.Candidates.empty());
	CHECK(Debug.Contains(L"new recovery draft가 여러 건"));
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_surface_leave_blocks_on_protect_false_and_exception[false]
TEST_CASE("PLAN-W6-0142 leaving is refused while the empty surface cannot be protected", "[W6-app][PLAN-W6-0142]")
{
	C_SURFACE S;
	S.App.Execute(DENY_CARD);
	S.App.Execute(DENY_DRAFT);
	const std::wstring sText = L"이탈 거부 본문";
	S.Type(sText);

	CHECK(S.Page().CanLeave() == E_RESULT::Denied);
	const HWND hWindow = S.Window().m_hWnd;
	send_message(hWindow, WM_CLOSE, 0, 0);
	C_APP_FIXTURE::Pump();

	REQUIRE(::IsWindow(hWindow));
	CHECK(S.App.nLeaveAsks == 0);
	CHECK_FALSE(S.Page().HasSession());
	CHECK(S.Text() == sText);
}

// 대응 원본: 없음. 카드 열기·닫기와 사용자 문서 전환을 잇는 주 경로다. 사용자 문서 전환이 빈 카드를 정리하지
// 않는 것은 원본 실행으로 확인했다. pytest node ID 는 존재하지 않는다.
TEST_CASE("W6 card-less text survives a card visit and a document switch", "[W6-app]")
{
	std::string sOtherDocument;
	C_SURFACE S({ u8"다른 카드"_s }, [&sOtherDocument](C_APP_FIXTURE& _App, const std::string&)
		{
			sOtherDocument = _App.CreateDocument(u8"둘째 문서"_s, 2);
		});
	S.App.Execute(DENY_CARD);
	const std::wstring sText = L"카드 없는 글";
	S.Type(sText);
	REQUIRE(S.Page().Save());

	S.ClickCard(S.Cards[0]);
	CHECK(S.CardId() == S.Cards[0]);
	REQUIRE(S.Page().CloseEditor() != E_RESULT::Denied);
	CHECK(S.Text() == sText);

	REQUIRE(S.Window().OpenDocumentLocal(sOtherDocument));
	CHECK(S.Text().empty());
	REQUIRE(S.Window().OpenDocumentLocal(S.sDocumentId));
	CHECK(S.Text() == sText);
	CHECK(S.App.nLeaveAsks == 0);
	CHECK(S.StoredCards().size() == 1);

	S.App.Execute("DROP TRIGGER deny_card");
	S.ClearText();
	const std::string sEmpty = S.EmptyCard();
	REQUIRE(S.Window().OpenDocumentLocal(sOtherDocument));
	CHECK_FALSE(S.Deleted(sEmpty));
}

// 대응 원본: 없음. 카드를 버리거나 지운 자리에 NEW 초안이 돌아오는 주 경로다(card_editor.py 의 DISCARD
// 갈래와 discard_session_for_deleted_card). pytest node ID 는 존재하지 않는다.
TEST_CASE("W6 discarding or deleting the open card brings the card-less text back", "[W6-app]")
{
	C_SURFACE S({ u8"버릴 카드"_s });
	S.App.Execute(DENY_CARD);
	const std::wstring sText = L"남는 글";
	S.Type(sText);
	REQUIRE(S.Page().OpenCard(S.Cards[0]));
	S.Replace(L"버릴 수정");
	S.App.Execute(DENY_SAVE);
	S.App.LeaveChoice = E_LEAVE::Discard;

	REQUIRE(S.Page().CloseEditor() != E_RESULT::Denied);
	CHECK(S.Text() == sText);

	REQUIRE(S.Page().OpenCard(S.Cards[0]));
	REQUIRE(S.Page().DeleteCards({ S.Cards[0] }));
	CHECK_FALSE(S.Page().HasSession());
	CHECK(S.Text() == sText);
}

// 대응 원본: 없음. 원본 _sync_empty_backing 의 idle 보호와 조합 중 종료다. pytest node ID 는 존재하지 않는다.
TEST_CASE("W6 card-less text is written by the idle autosave and survives a shutdown while composing", "[W6-app]")
{
	C_SURFACE S({}, [](C_APP_FIXTURE& _App, const std::string&)
		{
			_App.Execute("UPDATE data_policy_settings SET draft_idle_ms = 100 WHERE id = 1");
		});
	S.App.Execute(DENY_CARD);
	S.Type(L"자동 보호");
	for (int nAttempt = 0; nAttempt < 100 && S.NewDrafts().empty(); ++nAttempt)
	{
		::Sleep(50);
		C_APP_FIXTURE::Pump();
	}
	REQUIRE(S.NewDrafts().size() == 1);
	CHECK(S.NewDrafts()[0].sDraftText == u8"자동 보호"_s);

	S.Type(L" 확정");
	C_IME Ime(S.Window());
	Ime.Preedit(L"ㅎ");
	REQUIRE(S.Page().Editor().IsComposing());
	S.Restart();

	CHECK(S.Text() == L"자동 보호 확정");
}
