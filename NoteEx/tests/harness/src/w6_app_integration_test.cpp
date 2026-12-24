// W6 [W6-app] 결합 행 - 카드 이탈의 자동 저장·공용 이탈 게이트·에코 가드·조합 중 비활성화를
// 실제 CApplication + C_MAIN 위에서 본다. 원본은 tests/ui/test_main_window_integration.py·
// test_card_editor.py·test_immediate_paste_and_composer_draft.py·test_single_editor_surface.py 다.
// 실입력은 만들지 않는다 - 자기 시험 창에 메시지를 보낸다.
#include <catch_amalgamated.hpp>

#include "CCardList.h"
#include "CTextEditor.h"
#include "pynote/harness/app_fixture.h"

#include "Resource.h"
#include "pynote/core/application/draft_coordinator.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/win32_harness.h"

#include <imm.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace
{
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::send_message;
	using pynote::harness::literals::operator""_s;
	using E_LEAVE = C_DOCUMENT_PAGE::E_LEAVE_CHOICE;

	// 판정식에 긴 줄표를 직접 쓰면 Catch2 의 좁은 문자열화가 C4566 을 낸다.
	constexpr wchar_t IME_REFUSED[] = L"저장 실패 — 한글 IME 조합을 확정한 뒤 다시 시도";

	struct S_SEED
	{
		std::string sDocumentId;
		std::vector<std::string> Cards;
	};

	// 앱을 띄우기 전에 문서 하나와 그 카드들을 심는다. window-0 이 그 문서를 연다.
	S_SEED seed(C_APP_FIXTURE& _Fixture, const std::vector<std::string>& _Bodies)
	{
		S_SEED Seed;
		Seed.sDocumentId = _Fixture.CreateDocument(u8"결합 문서"_s, 1);
		for (const std::string& sBody : _Bodies)
		{
			Seed.Cards.push_back(_Fixture.CreateCard(Seed.sDocumentId, sBody));
		}
		_Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
		{
			domain::S_WORKSPACE_WINDOW Saved;
			REQUIRE(_Repositories.SaveWorkspaceWindow("window-0", { Seed.sDocumentId }, Seed.sDocumentId,
				&Saved) == storage::E_REPO_RESULT::Ok);
		});
		return(Seed);
	}

	std::wstring editor_text(C_MAIN& _Window)
	{
		const HWND hEditor = _Window.DocumentPage().EditorHwnd();
		std::wstring Text(static_cast<std::size_t>(::GetWindowTextLengthW(hEditor)) + 1, L'\0');
		Text.resize(static_cast<std::size_t>(::GetWindowTextW(hEditor, Text.data(), static_cast<int>(Text.size()))));
		return(Text);
	}

	// 원본 setPlainText 자리 - 전부 고른 뒤 친다.
	void replace_text(C_MAIN& _Window, const std::wstring& _sText)
	{
		send_message(_Window.DocumentPage().EditorHwnd(), EM_SETSEL, 0, -1);
		C_APP_FIXTURE::Type(_Window, _sText);
	}

	// 원본 _paste(insertFromMimeData) 자리 - 사용자의 클립보드를 건드리지 않는다.
	void paste(C_MAIN& _Window, const std::wstring& _sText)
	{
		REQUIRE(_Window.DocumentPage().Editor().InsertText(_sText, E_TEXT_INPUT_SOURCE::Paste));
	}

	std::vector<domain::S_CARD> cards(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
	{
		std::vector<domain::S_CARD> Result;
		REQUIRE(_Fixture.App().Repositories().ListCards(_sDocumentId, &Result) == storage::E_REPO_RESULT::Ok);
		return(Result);
	}

	bool status_has(const C_MAIN& _Window, const std::wstring& _sText)
	{
		return(C_APP_FIXTURE::StatusText(_Window).find(_sText) != std::wstring::npos);
	}

	void command(C_MAIN& _Window, int _nCommand)
	{
		send_message(_Window.m_hWnd, WM_COMMAND, MAKEWPARAM(_nCommand, 0), 0);
		C_APP_FIXTURE::Pump();
	}

	void close_window(HWND _hWindow)
	{
		send_message(_hWindow, WM_CLOSE, 0, 0);
		C_APP_FIXTURE::Pump();
	}

	const std::optional<std::string>& current_card(C_MAIN& _Window)
	{
		return(_Window.DocumentPage().CardList().Projection()->CurrentCardId());
	}

	// 행 가운데의 클라이언트 픽셀 좌표다(행 사각은 DIP).
	POINT row_point(C_MAIN& _Window, const std::string& _sCardId)
	{
		C_CARD_LIST& List = _Window.DocumentPage().CardList();
		const auto nRow = List.Projection()->RowForCard(_sCardId);
		REQUIRE(nRow);
		const S_DIP_RECT Row = List.RowRectDip(*nRow);
		const int nDpi = static_cast<int>(::GetDpiForWindow(_Window.DocumentPage().CardListHwnd()));
		const POINT Point{ ::MulDiv(Row.nLeft + Row.nWidth / 2, nDpi, USER_DEFAULT_SCREEN_DPI),
			::MulDiv(Row.nTop + Row.nHeight / 2, nDpi, USER_DEFAULT_SCREEN_DPI) };
		REQUIRE(List.HitTestRow(Point) == nRow);
		return(Point);
	}

	// 원본 _empty_point: 목록 영역 오른쪽 아래 귀퉁이 안쪽.
	POINT empty_point(C_MAIN& _Window)
	{
		const HWND hList = _Window.DocumentPage().CardListHwnd();
		RECT Client{};
		::GetClientRect(hList, &Client);
		const POINT Point{ Client.right - 11, Client.bottom - 11 };
		REQUIRE_FALSE(_Window.DocumentPage().CardList().HitTestRow(Point).has_value());
		return(Point);
	}

	void press(C_MAIN& _Window, POINT _Point)
	{
		send_message(_Window.DocumentPage().CardListHwnd(), WM_LBUTTONDOWN, MK_LBUTTON,
			MAKELPARAM(_Point.x, _Point.y));
	}

	void release(C_MAIN& _Window, POINT _Point)
	{
		send_message(_Window.DocumentPage().CardListHwnd(), WM_LBUTTONUP, 0, MAKELPARAM(_Point.x, _Point.y));
		C_APP_FIXTURE::Pump();
	}

	void click(C_MAIN& _Window, POINT _Point)
	{
		press(_Window, _Point);
		release(_Window, _Point);
	}

	void deny_card_save(C_APP_FIXTURE& _Fixture)
	{
		_Fixture.Execute("CREATE TRIGGER deny_save BEFORE UPDATE OF body ON cards "
			"BEGIN SELECT RAISE(ABORT, 'injected save'); END");
	}

	// 조합 문자열을 주입하는 IME 대역이다. 확정 요청(ImmNotifyIME)은 보내지 않게 막는다.
	class C_IME
	{
	public:
		explicit C_IME(C_MAIN& _Window)
			: m_hEditor(_Window.DocumentPage().EditorHwnd()), m_pScript(std::make_shared<S_SCRIPT>())
		{
			C_TEXT_EDITOR& Editor = _Window.DocumentPage().Editor();
			Editor.SetImeReader([pScript = m_pScript](HWND, LPARAM _lParam, auto* _pSnapshot) -> bool
				{
					if ((_lParam & GCS_RESULTSTR) != 0) { _pSnapshot->sResult = pScript->sResult; }
					if ((_lParam & GCS_COMPSTR) != 0) { _pSnapshot->sComposition = pScript->sComposition; }
					if ((_lParam & GCS_CURSORPOS) != 0) { _pSnapshot->nCompositionCursor = 1; }
					return(true);
				});
			Editor.SetImeNotifier([](HWND, DWORD) {});
		}

		void Preedit(const std::wstring& _sText)
		{
			m_pScript->sComposition = _sText;
			send_message(m_hEditor, WM_IME_STARTCOMPOSITION, 0, 0);
			send_message(m_hEditor, WM_IME_COMPOSITION, 0, GCS_COMPSTR | GCS_CURSORPOS);
		}

		void Commit(const std::wstring& _sText)
		{
			m_pScript->sResult = _sText;
			send_message(m_hEditor, WM_IME_COMPOSITION, 0, GCS_RESULTSTR);
			send_message(m_hEditor, WM_IME_ENDCOMPOSITION, 0, 0);
		}

		// 원본의 빈 QInputMethodEvent - 조합 글자를 버린다.
		void Cancel()
		{
			send_message(m_hEditor, WM_IME_COMPOSITION, 0, 0);
			send_message(m_hEditor, WM_IME_ENDCOMPOSITION, 0, 0);
		}

	private:
		struct S_SCRIPT
		{
			std::wstring sComposition;
			std::wstring sResult;
		};

		HWND m_hEditor;
		std::shared_ptr<S_SCRIPT> m_pScript;
	};

	// 목록의 실제 열기 경로(클릭·Enter)가 더티 세션을 묻지 않고 저장하는지 본다.
	void check_user_activation(bool _bMouse)
	{
		C_APP_FIXTURE Fixture;
		const S_SEED Seed = seed(Fixture, { u8"이전 카드"_s, u8"대상 카드"_s });
		Fixture.Start();
		C_MAIN& Window = Fixture.Window(0);
		REQUIRE(Window.OpenCard(Seed.Cards[0]));
		replace_text(Window, L"실제 소비자 경로 자동 저장");
		const std::size_t nRevisions = Fixture.RevisionCount(Seed.Cards[0]);
		REQUIRE(Fixture.Card(Seed.Cards[0]).sBody == u8"이전 카드"_s);

		if (_bMouse) { click(Window, row_point(Window, Seed.Cards[1])); }
		else
		{
			C_CARD_LIST& List = Window.DocumentPage().CardList();
			const auto nRow = List.Projection()->RowForCard(Seed.Cards[1]);
			REQUIRE(nRow);
			List.SetCurrentRow(*nRow);
			::SetFocus(Window.DocumentPage().CardListHwnd());
			send_message(Window.DocumentPage().CardListHwnd(), WM_KEYDOWN, VK_RETURN, 1);
			C_APP_FIXTURE::Pump();
		}

		CHECK(current_card(Window) == std::optional<std::string>(Seed.Cards[1]));
		CHECK(editor_text(Window) == L"대상 카드");
		CHECK(Window.DocumentPage().HasSession());
		CHECK(Fixture.Card(Seed.Cards[0]).sBody == u8"실제 소비자 경로 자동 저장"_s);
		CHECK(Fixture.RevisionCount(Seed.Cards[0]) == nRevisions + 1);
		CHECK(Fixture.nLeaveAsks == 0);
	}
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_user_card_click_and_enter_auto_save_dirty_session[mouse]
TEST_CASE("PLAN-W6-0066 user card click auto saves the dirty session", "[W6-app][PLAN-W6-0066]")
{
	check_user_activation(true);
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_user_card_click_and_enter_auto_save_dirty_session[enter]
TEST_CASE("PLAN-W6-0067 user card Enter auto saves the dirty session", "[W6-app][PLAN-W6-0067]")
{
	check_user_activation(false);
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_document_switch_and_app_exit_share_leave_gate_and_protect_draft
TEST_CASE("PLAN-W6-0076 document switch and window close share the leave gate and protect the draft",
	"[W6-app][PLAN-W6-0076]")
{
	C_APP_FIXTURE Fixture;
	const std::string sOtherId = Fixture.CreateDocument(u8"둘째 문서"_s, 2);
	const S_SEED Seed = seed(Fixture, { u8"첫 카드"_s });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	replace_text(Window, L"미저장");
	deny_card_save(Fixture);
	REQUIRE(Fixture.Drafts(Seed.sDocumentId).empty());
	Fixture.LeaveChoice = E_LEAVE::Cancel;

	CHECK_FALSE(Window.OpenDocumentLocal(sOtherId));
	CHECK(*Window.DocumentId() == Seed.sDocumentId);
	CHECK(Window.DocumentPage().HasDirtySession());
	const auto Drafts = Fixture.Drafts(Seed.sDocumentId);
	REQUIRE(Drafts.size() == 1);
	CHECK(Drafts[0].sDraftText == u8"미저장"_s);
	CHECK(Fixture.nLeaveAsks == 1);

	const HWND hWindow = Window.m_hWnd;
	close_window(hWindow);
	REQUIRE(::IsWindow(hWindow) != FALSE);
	CHECK(Fixture.nLeaveAsks == 2);
	CHECK(Window.DocumentPage().HasDirtySession());

	Fixture.LeaveChoice = E_LEAVE::Discard;
	close_window(hWindow);
	CHECK(::IsWindow(hWindow) == FALSE);
	CHECK(Fixture.nLeaveAsks == 3);
	// 마지막 창이 닫혀 앱이 내려갔다 - 저장 내용은 앱을 거둔 뒤 읽는다.
	Fixture.Stop();
	CHECK(Fixture.Card(Seed.Cards[0]).sBody == u8"첫 카드"_s);
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_document_switch_and_window_close_auto_save_dirty_sessions
TEST_CASE("PLAN-W6-0078 document switch and window close auto save dirty sessions", "[W6-app][PLAN-W6-0078]")
{
	C_APP_FIXTURE Fixture;
	const std::string sSecondId = Fixture.CreateDocument(u8"종료할 문서"_s, 2);
	const std::string sSecondCard = Fixture.CreateCard(sSecondId, u8"종료할 카드"_s);
	const S_SEED Seed = seed(Fixture, { u8"전환할 카드"_s });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	replace_text(Window, L"문서 전환에서 자동 저장할 본문");
	const std::size_t nFirstRevisions = Fixture.RevisionCount(Seed.Cards[0]);

	REQUIRE(Window.OpenDocumentLocal(sSecondId));
	CHECK(*Window.DocumentId() == sSecondId);
	CHECK(Fixture.Card(Seed.Cards[0]).sBody == u8"문서 전환에서 자동 저장할 본문"_s);
	CHECK(Fixture.RevisionCount(Seed.Cards[0]) == nFirstRevisions + 1);

	REQUIRE(Window.OpenCard(sSecondCard));
	replace_text(Window, L"창 닫기에서 자동 저장할 본문");
	const std::size_t nSecondRevisions = Fixture.RevisionCount(sSecondCard);
	const HWND hWindow = Window.m_hWnd;
	close_window(hWindow);

	CHECK(::IsWindow(hWindow) == FALSE);
	CHECK(Fixture.nLeaveAsks == 0);
	CHECK(Fixture.Messages.empty());
	// 마지막 창이 닫혀 앱이 내려갔다 - 저장 내용은 앱을 거둔 뒤 읽는다.
	Fixture.Stop();
	const auto Closed = Fixture.Card(sSecondCard);
	CHECK(Closed.sBody == u8"창 닫기에서 자동 저장할 본문"_s);
	CHECK_FALSE(Closed.nDeletedAtUs);
	std::vector<domain::S_CARD_REVISION> Revisions;
	std::vector<domain::S_EDIT_EVENT> Events;
	Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
		{
			REQUIRE(_Repositories.ListRevisions(sSecondCard, &Revisions) == storage::E_REPO_RESULT::Ok);
			REQUIRE(_Repositories.ListEvents(sSecondId, &Events) == storage::E_REPO_RESULT::Ok);
		});
	CHECK(Revisions.size() == nSecondRevisions + 1);
	CHECK(std::none_of(Events.begin(), Events.end(), [&](const domain::S_EDIT_EVENT& _Event)
		{
			return(_Event.sCardId == std::optional<std::string>(sSecondCard) &&
				_Event.eEventType == domain::E_EVENT_TYPE::Delete);
		}));
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_page_content_change_echo_guard_suppresses_self_echo_and_recovers
// 새로고침 관측은 현재 카드다 - 페이지를 다시 읽으면 선택·현재가 버려진다.
TEST_CASE("PLAN-W7-0038 the page does not reload on its own publish and reloads again afterwards",
	"[W6-app][PLAN-W7-0038]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, { u8"확정 본문"_s });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	int nPublished = 0;
	const auto nToken = Fixture.App().ChangeBus().Subscribe([&](const std::string&) { ++nPublished; });
	replace_text(Window, L"내용 변경");

	// 저장은 페이지의 내용 변경 통지다. 자기 발행이 되돌아와 새로고침되지 않아야 한다.
	command(Window, IDM_SAVE_CARD);
	CHECK(nPublished == 1);
	CHECK(current_card(Window) == std::optional<std::string>(Seed.Cards[0]));

	// 가드가 풀렸으므로 다음 독립 발행은 새로고침한다.
	REQUIRE(Fixture.App().PublishDocumentChange(Seed.sDocumentId));
	CHECK(nPublished == 2);
	CHECK_FALSE(current_card(Window));
	CHECK(Fixture.App().ChangeBus().Unsubscribe(nToken));
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_window_deactivate_during_ime_never_opens_dialog_or_blocks_event
TEST_CASE("PLAN-W5-0022 deactivation during composition asks nothing and protection resumes afterwards",
	"[W6-app][PLAN-W5-0022]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, { u8"IME 전환 카드"_s });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	replace_text(Window, L"조합 중 전환할 미저장 본문");
	const std::size_t nRevisions = Fixture.RevisionCount(Seed.Cards[0]);
	C_IME Ime(Window);
	Ime.Preedit(L"ㅎ");
	REQUIRE(Window.DocumentPage().ComposingDraftId());
	// 조합 중에는 유휴 타이머가 내려간다.
	REQUIRE(Fixture.App().PendingDraftTimers().empty());

	send_message(Window.m_hWnd, WM_ACTIVATE, WA_INACTIVE, 0);

	CHECK(Fixture.Messages.empty());
	CHECK(Fixture.nLeaveAsks == 0);
	CHECK(::IsWindowEnabled(Window.m_hWnd) != FALSE);
	CHECK(Window.DocumentPage().Editor().IsComposing());
	CHECK(Fixture.Drafts(Seed.sDocumentId).empty());
	CHECK(Fixture.RevisionCount(Seed.Cards[0]) == nRevisions);
	CHECK(status_has(Window, IME_REFUSED));

	Ime.Cancel();
	REQUIRE_FALSE(Window.DocumentPage().ComposingDraftId());
	const auto Timers = Fixture.App().PendingDraftTimers();
	REQUIRE(Timers.size() == 1);
	send_message(C_APP_FIXTURE::Dispatcher(), WM_TIMER, Timers.front(), 0);
	const auto Drafts = Fixture.Drafts(Seed.sDocumentId);
	REQUIRE(Drafts.size() == 1);
	CHECK(Drafts[0].sDraftText == u8"조합 중 전환할 미저장 본문"_s);
	CHECK(status_has(Window, L"초안 보호됨 "));

	CHECK(Window.DocumentPage().Save());
	CHECK(Fixture.RevisionCount(Seed.Cards[0]) == nRevisions + 1);
}

// 대응 원본: tests/ui/test_card_editor.py::test_editor_keeps_committed_card_unchanged_until_ctrl_s
TEST_CASE("PLAN-W6-0019 the committed card stays unchanged until the save command", "[W6-app][PLAN-W6-0019][WTL-CAP-FI-083]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, { u8"기존 본문"_s });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	const auto Before = Fixture.Card(Seed.Cards[0]);
	int nPublished = 0;
	const auto nToken = Fixture.App().ChangeBus().Subscribe([&](const std::string&) { ++nPublished; });

	replace_text(Window, L"changed");

	const auto Editing = Fixture.Card(Seed.Cards[0]);
	CHECK(Editing.sBody == Before.sBody);
	CHECK(Editing.sCurrentRevisionId == Before.sCurrentRevisionId);
	CHECK(Editing.nUpdatedAtUs == Before.nUpdatedAtUs);
	CHECK(nPublished == 0);
	CHECK(status_has(Window, L"편집 중"));

	command(Window, IDM_SAVE_CARD);

	CHECK(Fixture.Card(Seed.Cards[0]).sBody == "changed");
	CHECK(nPublished == 1);
	CHECK(status_has(Window, L"모든 변경 저장됨"));
	CHECK(Window.DocumentPage().HasSession());
	CHECK(Fixture.App().ChangeBus().Unsubscribe(nToken));
}

// 대응 원본: tests/ui/test_card_editor.py::test_find_replace_wrap_font_zoom_and_dirty_close
TEST_CASE("PLAN-W5-0002 find replace wrap zoom and dirty close", "[W6-app][PLAN-W5-0002]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, { "alpha beta alpha" });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	C_TEXT_EDITOR& Editor = Window.DocumentPage().Editor();
	REQUIRE(Editor.FindText(L"beta", false, false));
	DWORD nStart = 0;
	DWORD nEnd = 0;
	::SendMessageW(Window.DocumentPage().EditorHwnd(), EM_GETSEL,
		reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd));
	CHECK((nStart == 6 && nEnd == 10));
	CHECK(Editor.ReplaceOne(L"beta", L"감마", false));
	CHECK(Editor.ReplaceAll(L"alpha", L"A", false) == 2);
	Editor.SetWrap(false);
	CHECK_FALSE(Editor.Wrap());
	const int nSize = Editor.FontPointSize();
	{
		BYTE Previous[256]{};
		REQUIRE(::GetKeyboardState(Previous) != FALSE);
		BYTE Keys[256]{};
		Keys[VK_CONTROL] = Keys[VK_LCONTROL] = 0x80;
		REQUIRE(::SetKeyboardState(Keys) != FALSE);
		send_message(Window.DocumentPage().EditorHwnd(), WM_KEYDOWN, VK_OEM_PLUS, 1);
		::SetKeyboardState(Previous);
	}
	CHECK(Editor.FontPointSize() > nSize);
	REQUIRE(editor_text(Window) == L"A 감마 A");

	// 원본의 choice_provider 는 저장에 실패해 묻게 된 자리에 둔다.
	deny_card_save(Fixture);
	Fixture.LeaveChoice = E_LEAVE::Cancel;
	command(Window, IDM_BACK);
	CHECK(Fixture.nLeaveAsks == 1);
	CHECK(Window.DocumentPage().HasSession());
	CHECK(editor_text(Window) == L"A 감마 A");

	Fixture.LeaveChoice = E_LEAVE::Discard;
	command(Window, IDM_BACK);
	CHECK(Fixture.nLeaveAsks == 2);
	CHECK_FALSE(Window.DocumentPage().HasSession());
	CHECK(Fixture.Card(Seed.Cards[0]).sBody == "alpha beta alpha");
	CHECK(editor_text(Window).empty());
	CHECK(::IsWindowEnabled(Window.DocumentPage().EditorHwnd()) != FALSE);
}

// 대응 원본: tests/ui/test_card_editor.py::test_default_close_auto_saves_without_close_dialog
TEST_CASE("PLAN-W6-0020 the default close saves without asking", "[W6-app][PLAN-W6-0020]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, { u8"기존 본문"_s });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	replace_text(Window, L"대화 없이 자동 저장할 본문");
	const std::size_t nRevisions = Fixture.RevisionCount(Seed.Cards[0]);

	command(Window, IDM_BACK);

	CHECK(Fixture.nLeaveAsks == 0);
	CHECK_FALSE(Window.DocumentPage().HasSession());
	CHECK(Fixture.Card(Seed.Cards[0]).sBody == u8"대화 없이 자동 저장할 본문"_s);
	CHECK(Fixture.RevisionCount(Seed.Cards[0]) == nRevisions + 1);
}

// 대응 원본: tests/ui/test_card_editor.py::test_choice_provider_preserves_save_discard_and_keep_editing
// 네이티브는 자동 저장이 실패한 때에만 묻는다. 저장 선택은 질문 자리에서 장애를 걷어 낸다.
TEST_CASE("PLAN-W6-0021 the leave choices save discard and keep editing", "[W6-app][PLAN-W6-0021][WTL-CAP-FI-087]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, { u8"기존 본문"_s });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	replace_text(Window, L"명시 SAVE 본문");
	const std::size_t nRevisions = Fixture.RevisionCount(Seed.Cards[0]);
	deny_card_save(Fixture);
	Fixture.LeaveChoice = E_LEAVE::Save;
	Fixture.OnAskLeave = [&]() { Fixture.Execute("DROP TRIGGER deny_save"); };
	command(Window, IDM_BACK);
	CHECK(Fixture.nLeaveAsks == 1);
	CHECK_FALSE(Window.DocumentPage().HasSession());
	CHECK(Fixture.Card(Seed.Cards[0]).sBody == u8"명시 SAVE 본문"_s);
	CHECK(Fixture.RevisionCount(Seed.Cards[0]) == nRevisions + 1);
	Fixture.OnAskLeave = {};

	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	replace_text(Window, L"명시 DISCARD 본문");
	deny_card_save(Fixture);
	Fixture.LeaveChoice = E_LEAVE::Discard;
	command(Window, IDM_BACK);
	CHECK(Fixture.nLeaveAsks == 2);
	CHECK_FALSE(Window.DocumentPage().HasSession());
	CHECK(Fixture.Card(Seed.Cards[0]).sBody == u8"명시 SAVE 본문"_s);
	CHECK(Fixture.RevisionCount(Seed.Cards[0]) == nRevisions + 1);
	CHECK(Fixture.Drafts(Seed.sDocumentId).empty());

	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	replace_text(Window, L"명시 KEEP_EDITING 본문");
	Fixture.LeaveChoice = E_LEAVE::Cancel;
	command(Window, IDM_BACK);
	CHECK(Fixture.nLeaveAsks == 3);
	CHECK(Window.DocumentPage().HasDirtySession());
	CHECK(editor_text(Window) == L"명시 KEEP_EDITING 본문");
	Fixture.LeaveChoice = E_LEAVE::Discard;
	command(Window, IDM_BACK);
	CHECK_FALSE(Window.DocumentPage().HasSession());
}

// 대응 원본: tests/ui/test_card_editor.py::test_leave_asks_once_only_after_protection_succeeds_and_save_fails
TEST_CASE("PLAN-W6-0022 leaving asks once and only after the draft is protected", "[W6-app][PLAN-W6-0022]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, { u8"기존 본문"_s });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	replace_text(Window, L"보호 뒤 저장에 실패할 본문");
	deny_card_save(Fixture);
	std::string sProtectedAtAsk;
	Fixture.OnAskLeave = [&]()
		{
			const auto Drafts = Fixture.Drafts(Seed.sDocumentId);
			if (Drafts.size() == 1) { sProtectedAtAsk = Drafts[0].sDraftText; }
		};

	CHECK_FALSE(Window.ApproveDocumentLeave());

	CHECK(Fixture.nLeaveAsks == 1);
	CHECK(sProtectedAtAsk == u8"보호 뒤 저장에 실패할 본문"_s);
	CHECK(Window.DocumentPage().HasDirtySession());
	CHECK(editor_text(Window) == L"보호 뒤 저장에 실패할 본문");
}

// 대응 원본: tests/ui/test_card_editor.py::test_leave_rejects_without_dialog_when_ime_protection_fails
TEST_CASE("PLAN-W6-0023 leaving is refused without a question while composing", "[W6-app][PLAN-W6-0023]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, { u8"기존 본문"_s });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	replace_text(Window, L"보호할 수 없는 본문");
	const std::size_t nRevisions = Fixture.RevisionCount(Seed.Cards[0]);
	C_IME Ime(Window);
	Ime.Preedit(L"ㅎ");

	CHECK_FALSE(Window.ApproveDocumentLeave());

	CHECK(Fixture.nLeaveAsks == 0);
	CHECK(Fixture.RevisionCount(Seed.Cards[0]) == nRevisions);
	CHECK_FALSE(Window.DocumentPage().HasSaveFailed());
	CHECK(Window.DocumentPage().HasSession());
	CHECK(status_has(Window, IME_REFUSED));

	Ime.Cancel();
	deny_card_save(Fixture);
	Fixture.LeaveChoice = E_LEAVE::Discard;
	CHECK(Window.ApproveDocumentLeave());
	CHECK_FALSE(Window.DocumentPage().HasSession());
}

// 대응 원본: tests/ui/test_card_editor.py::test_leave_rejects_without_save_or_dialog_when_protection_write_fails
TEST_CASE("PLAN-W6-0024 leaving is refused without save or question when the draft write fails",
	"[W6-app][PLAN-W6-0024][WTL-CAP-NC-015]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, { u8"기존 본문"_s });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	replace_text(Window, L"보호 쓰기에 실패할 본문");
	const std::size_t nRevisions = Fixture.RevisionCount(Seed.Cards[0]);
	Fixture.Execute("CREATE TRIGGER deny_draft BEFORE INSERT ON drafts "
		"BEGIN SELECT RAISE(ABORT, 'injected draft write'); END");
	deny_card_save(Fixture);

	CHECK_FALSE(Window.ApproveDocumentLeave());

	CHECK(Window.DocumentPage().HasDirtySession());
	CHECK(status_has(Window, L"저장 실패"));
	CHECK(status_has(Window, L"injected draft write"));
	CHECK_FALSE(Window.DocumentPage().HasSaveFailed());
	CHECK(Fixture.nLeaveAsks == 0);
	CHECK(Fixture.RevisionCount(Seed.Cards[0]) == nRevisions);

	// 원본 can_leave_editor(protect_now=False) - 보호 단계 없는 승인은 저장 실패 뒤 버리기가 된다.
	Fixture.LeaveChoice = E_LEAVE::Discard;
	CHECK(Window.DocumentPage().CanLeave() != pynote::core::application::E_LEAVE_RESULT::Denied);
	CHECK(Fixture.nLeaveAsks == 1);
}

// 대응 원본: tests/ui/test_card_editor.py::test_card_switch_uses_leave_gate_and_protects_before_choice
TEST_CASE("PLAN-W6-0027 switching the card uses the leave gate and protects before asking",
	"[W6-app][PLAN-W6-0027]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, { u8"첫 본문"_s, u8"둘째 본문"_s });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	replace_text(Window, L"미저장 변경");
	deny_card_save(Fixture);
	bool bProtectedAtAsk = false;
	Fixture.OnAskLeave = [&]() { bProtectedAtAsk = Fixture.Drafts(Seed.sDocumentId).size() == 1; };

	click(Window, row_point(Window, Seed.Cards[1]));
	CHECK(Fixture.nLeaveAsks == 1);
	CHECK(bProtectedAtAsk);
	CHECK(editor_text(Window) == L"미저장 변경");
	CHECK(Window.DocumentPage().HasDirtySession());

	Fixture.LeaveChoice = E_LEAVE::Discard;
	click(Window, row_point(Window, Seed.Cards[1]));
	CHECK(Fixture.nLeaveAsks == 2);
	CHECK(current_card(Window) == std::optional<std::string>(Seed.Cards[1]));
	CHECK(editor_text(Window) == L"둘째 본문");
}

// 대응 원본: tests/ui/test_card_editor.py::test_card_switch_auto_saves_revision_before_opening_next_card
TEST_CASE("PLAN-W6-0028 switching the card saves a revision before opening the next one",
	"[W6-app][PLAN-W6-0028]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, { u8"첫 본문"_s, u8"둘째 본문"_s });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	replace_text(Window, L"전환 전에 자동 저장할 본문");
	const std::size_t nRevisions = Fixture.RevisionCount(Seed.Cards[0]);

	REQUIRE(Window.OpenCard(Seed.Cards[1]));

	CHECK(Fixture.Card(Seed.Cards[0]).sBody == u8"전환 전에 자동 저장할 본문"_s);
	CHECK(Fixture.RevisionCount(Seed.Cards[0]) == nRevisions + 1);
	CHECK(editor_text(Window) == L"둘째 본문");
	CHECK(Fixture.nLeaveAsks == 0);
}

// 대응 원본: tests/ui/test_card_editor.py::test_workspace_emits_model_data_changed_only_after_successful_save
TEST_CASE("PLAN-W6-0030 the list body changes only after a successful save", "[W6-app][PLAN-W6-0030]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, { u8"기존 본문"_s });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	C_CARD_LIST& List = Window.DocumentPage().CardList();
	const auto* pProjection = List.Projection();
	const int nScroll = List.ScrollOffsetDip();
	const auto body = [&]() { return(std::string(pProjection->FullBodyForCard(Seed.Cards[0]).value_or(""))); };

	replace_text(Window, L"committed");

	CHECK(body() == u8"기존 본문"_s);
	CHECK(pProjection->IsCardDirty(Seed.Cards[0]));

	command(Window, IDM_SAVE_CARD);

	CHECK(body() == "committed");
	CHECK_FALSE(pProjection->IsCardDirty(Seed.Cards[0]));
	CHECK(List.TooltipTextForRow(0).find(L"리비전 2개") != std::wstring::npos);
	CHECK(current_card(Window) == std::optional<std::string>(Seed.Cards[0]));
	CHECK(pProjection->SelectedCardIds() == std::vector<std::string>{ Seed.Cards[0] });
	CHECK(List.ScrollOffsetDip() == nScroll);
}

// 대응 원본: tests/ui/test_card_editor.py::test_document_page_updates_card_preview_revision_and_dirty_after_save
TEST_CASE("PLAN-W6-0031 the page updates preview revision and dirty flag after save", "[W6-app][PLAN-W6-0031]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, { u8"기존 본문"_s });
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(Seed.Cards[0]));
	C_CARD_LIST& List = Window.DocumentPage().CardList();
	const auto* pProjection = List.Projection();
	const auto preview = [&]()
		{
			const auto Preview = pProjection->PreviewForCard(Seed.Cards[0]);
			REQUIRE(Preview);
			return(Preview->sText);
		};

	replace_text(Window, L"목록에 즉시 반영할 본문");
	CHECK(pProjection->IsCardDirty(Seed.Cards[0]));
	CHECK(preview() == u8"기존 본문"_s);

	CHECK(Window.DocumentPage().Save());

	CHECK(preview() == u8"목록에 즉시 반영할 본문"_s);
	CHECK(List.TooltipTextForRow(0).find(L"리비전 2개") != std::wstring::npos);
	CHECK_FALSE(pProjection->IsCardDirty(Seed.Cards[0]));
}

// 대응 원본: tests/ui/test_immediate_paste_and_composer_draft.py::test_empty_click_auto_saves_and_returns_focus_to_editor
TEST_CASE("PLAN-W5-0020 empty click saves and returns focus to the editor", "[W6-app][PLAN-W5-0020]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, {});
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	paste(Window, L"자동저장 원본");
	const auto Cards = cards(Fixture, Seed.sDocumentId);
	REQUIRE(Cards.size() == 1);
	replace_text(Window, L"빈 공간 클릭으로 저장할 본문");

	click(Window, empty_point(Window));

	CHECK(::GetFocus() == Window.DocumentPage().EditorHwnd());
	CHECK(Fixture.Card(Cards[0].sId).sBody == u8"빈 공간 클릭으로 저장할 본문"_s);
	CHECK_FALSE(Window.DocumentPage().HasSession());
	CHECK(Fixture.nLeaveAsks == 0);
}

// 대응 원본: tests/ui/test_immediate_paste_and_composer_draft.py::test_preedit_only_empty_surface_refuses_leave_until_composition_ends
TEST_CASE("PLAN-W6-0043 a preedit on the empty surface refuses leaving until composition ends",
	"[W6-app][PLAN-W6-0043]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, {});
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	C_IME Ime(Window);
	Ime.Preedit(L"ㅎ");

	CHECK(Window.DocumentPage().CanLeave() == pynote::core::application::E_LEAVE_RESULT::Denied);
	CHECK(cards(Fixture, Seed.sDocumentId).empty());

	Ime.Cancel();
	CHECK(Window.DocumentPage().CanLeave() != pynote::core::application::E_LEAVE_RESULT::Denied);
	CHECK(Fixture.nLeaveAsks == 0);
}

// 대응 원본: tests/ui/test_immediate_paste_and_composer_draft.py::test_connected_editor_protect_now_is_refused_while_ime_composing
TEST_CASE("PLAN-W6-0045 protection of a connected editor is refused while composing", "[W6-app][PLAN-W6-0045]")
{
	C_APP_FIXTURE Fixture;
	seed(Fixture, {});
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	paste(Window, L"편집할 카드");
	REQUIRE(Window.DocumentPage().HasSession());
	REQUIRE_FALSE(Window.DocumentPage().HasDirtySession());
	C_IME Ime(Window);
	Ime.Preedit(L"ㅎ");

	CHECK_FALSE(Window.Protect());
	const auto sDraftId = Window.DocumentPage().ComposingDraftId();
	REQUIRE(sDraftId);
	CHECK(Fixture.App().DraftCoordinator().IsImeComposing(*sDraftId));

	Ime.Cancel();
	CHECK(Window.Protect());
	CHECK_FALSE(Fixture.App().DraftCoordinator().IsImeComposing(*sDraftId));
}

// 대응 원본: tests/ui/test_immediate_paste_and_composer_draft.py::test_ime_commit_then_empty_click_clears_composing_and_runs_gate
TEST_CASE("PLAN-W6-0046 a commit between press and release on empty space saves the committed text",
	"[W6-app][PLAN-W6-0046]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, {});
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	paste(Window, L"IME 전환을 확인할 카드");
	const auto Cards = cards(Fixture, Seed.sDocumentId);
	REQUIRE(Cards.size() == 1);
	const std::size_t nRevisions = Fixture.RevisionCount(Cards[0].sId);
	C_IME Ime(Window);
	Ime.Preedit(L"ㅎ");
	REQUIRE(Window.DocumentPage().ComposingDraftId());
	const POINT Point = empty_point(Window);

	press(Window, Point);
	Ime.Commit(L"한");
	REQUIRE_FALSE(Window.DocumentPage().ComposingDraftId());
	REQUIRE(editor_text(Window) == L"IME 전환을 확인할 카드한");
	REQUIRE(Window.DocumentPage().HasDirtySession());
	release(Window, Point);

	CHECK(::GetFocus() == Window.DocumentPage().EditorHwnd());
	CHECK(Fixture.Card(Cards[0].sId).sBody == u8"IME 전환을 확인할 카드한"_s);
	CHECK(Fixture.RevisionCount(Cards[0].sId) == nRevisions + 1);
	CHECK_FALSE(Window.DocumentPage().HasSession());
	CHECK(editor_text(Window).empty());
}

// 대응 원본: tests/ui/test_immediate_paste_and_composer_draft.py::test_window_close_is_refused_while_connected_ime_composing
TEST_CASE("PLAN-W6-0047 window close is refused with a report while composing", "[W6-app][PLAN-W6-0047]")
{
	C_APP_FIXTURE Fixture;
	seed(Fixture, {});
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	paste(Window, L"창 종료 IME 카드");
	REQUIRE_FALSE(Window.DocumentPage().HasDirtySession());
	C_IME Ime(Window);
	Ime.Preedit(L"ㅎ");
	const auto sDraftId = Window.DocumentPage().ComposingDraftId();
	REQUIRE(sDraftId);
	const HWND hWindow = Window.m_hWnd;

	close_window(hWindow);

	REQUIRE(::IsWindow(hWindow) != FALSE);
	REQUIRE(Fixture.Messages.size() == 1);
	CHECK(Fixture.Messages[0].nIcon == static_cast<UINT>(MB_ICONERROR));
	CHECK(Window.DocumentPage().ComposingDraftId() == sDraftId);
	CHECK(Fixture.App().DraftCoordinator().IsImeComposing(*sDraftId));

	Ime.Cancel();
	close_window(hWindow);
	CHECK(::IsWindow(hWindow) == FALSE);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_surface_save_never_calls_coordinator[shortcut]
TEST_CASE("PLAN-W6-0113 the save command on the empty surface saves nothing", "[W6-app][PLAN-W6-0113]")
{
	C_APP_FIXTURE Fixture;
	const S_SEED Seed = seed(Fixture, {});
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);

	command(Window, IDM_SAVE_CARD);

	// 저장 조정기에 닿으면 빈 편집면에는 넘길 초안이 없어 실패로 남는다.
	CHECK(Window.DocumentPage().Save());
	CHECK_FALSE(Window.DocumentPage().HasSaveFailed());
	CHECK_FALSE(Window.DocumentPage().HasSession());
	CHECK(cards(Fixture, Seed.sDocumentId).empty());
	CHECK(status_has(Window, L"모든 변경 저장됨"));
	CHECK(Fixture.Messages.empty());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_real_failure_modal_keep_editing_restores_focus
// 질문 상자는 대역이다 - 상자가 포커스를 가져간 자리를 흉내 낸다.
TEST_CASE("PLAN-W5-0048 keep editing after a save failure restores the editor focus", "[W6-app][PLAN-W5-0048]")
{
	C_APP_FIXTURE Fixture;
	seed(Fixture, {});
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	paste(Window, L"모달 원본");
	replace_text(Window, L"저장 실패 본문");
	deny_card_save(Fixture);
	Fixture.LeaveChoice = E_LEAVE::Cancel;
	Fixture.OnAskLeave = [&]() { ::SetFocus(Window.DocumentPage().CardListHwnd()); };

	click(Window, empty_point(Window));

	CHECK(Fixture.nLeaveAsks == 1);
	CHECK(Window.DocumentPage().HasDirtySession());
	CHECK(::GetFocus() == Window.DocumentPage().EditorHwnd());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_clean_connected_preedit_blocks_every_leave_entrypoint[other-document]
TEST_CASE("PLAN-W5-0055 clean connected preedit blocks switching the document", "[W6-app][PLAN-W5-0055]")
{
	C_APP_FIXTURE Fixture;
	const std::string sOtherId = Fixture.CreateDocument(u8"다른 문서"_s, 2);
	const S_SEED Seed = seed(Fixture, {});
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	paste(Window, L"clean IME 카드");
	const auto Cards = cards(Fixture, Seed.sDocumentId);
	REQUIRE(Cards.size() == 1);
	const std::size_t nRevisions = Fixture.RevisionCount(Cards[0].sId);
	C_IME Ime(Window);
	Ime.Preedit(L"ㅎ");
	const auto sDraftId = Window.DocumentPage().ComposingDraftId();
	REQUIRE(sDraftId);

	CHECK_FALSE(Window.OpenDocumentLocal(sOtherId));

	CHECK(*Window.DocumentId() == Seed.sDocumentId);
	CHECK(Window.DocumentPage().ComposingDraftId() == sDraftId);
	CHECK(Fixture.RevisionCount(Cards[0].sId) == nRevisions);
	CHECK(Fixture.nLeaveAsks == 0);
	Ime.Cancel();
	CHECK_FALSE(Fixture.App().DraftCoordinator().IsImeComposing(*sDraftId));
}
