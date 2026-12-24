#include <catch_amalgamated.hpp>

#include "CCardList.h"
#include "CTextEditor.h"
#include "CWindowLayout.h"
#include "Resource.h"
#include "pynote/core/application/purge_service.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/harness/app_fixture.h"
#include "pynote/harness/win32_harness.h"
#include "pynote/platform/win32_device_settings.h"

#include <sqlite3/sqlite3.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

// 편집 중인 글·초안·창 닫기에서 아직 아무 시험도 단언하지 않던 자리다. 기대값은 파이썬 원본
// (src/pynote 와 tests/ui)의 관측이다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace fs = std::filesystem;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::send_message;
	using pynote::harness::literals::operator""_s;
	using E_LEAVE = C_DOCUMENT_PAGE::E_LEAVE_CHOICE;

	constexpr wchar_t TYPED[] = L"미저장 본문";
	const std::string TYPED_UTF8 = u8"미저장 본문"_s;

	void command(C_MAIN& _Window, int _nCommand)
	{
		send_message(_Window.m_hWnd, WM_COMMAND, MAKEWPARAM(_nCommand, 0), 0);
		C_APP_FIXTURE::Pump();
	}

	HWND editor_hwnd(C_MAIN& _Window) { return(_Window.DocumentPage().EditorHwnd()); }
	std::wstring editor_text(C_MAIN& _Window) { return(_Window.DocumentPage().Editor().PlainText()); }

	std::wstring footer_text(C_MAIN& _Window)
	{
		wchar_t Text[256]{};
		::GetWindowTextW(_Window.DocumentPage().StatusLabelHwnd(), Text, 256);
		return(Text);
	}

	std::vector<domain::S_CARD> cards_of(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
	{
		std::vector<domain::S_CARD> Cards;
		REQUIRE(_Fixture.App().Repositories().ListCards(_sDocumentId, &Cards) == storage::E_REPO_RESULT::Ok);
		return(Cards);
	}

	void save_workspaces(C_APP_FIXTURE& _Fixture, const std::vector<std::string>& _DocumentIds)
	{
		_Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
		{
			for (std::size_t i = 0; i < _DocumentIds.size(); ++i)
			{
				domain::S_WORKSPACE_WINDOW Saved;
				REQUIRE(_Repositories.SaveWorkspaceWindow("window-" + std::to_string(i),
					{ _DocumentIds[i] }, _DocumentIds[i], &Saved) == storage::E_REPO_RESULT::Ok);
			}
		});
	}

	void deny_card_save(C_APP_FIXTURE& _Fixture)
	{
		_Fixture.Execute("CREATE TRIGGER deny_save BEFORE UPDATE OF body ON cards "
			"BEGIN SELECT RAISE(ABORT, 'injected save'); END");
	}

	// 새 카드의 리비전이 적히는 순간 해시가 틀린 초안을 심는다 - 카드는 만들어지고 연결만 실패한다.
	void block_linking(C_APP_FIXTURE& _Fixture)
	{
		_Fixture.Execute("CREATE TRIGGER block_link AFTER INSERT ON card_revisions BEGIN "
			"INSERT INTO drafts(id, document_id, card_id, draft_kind, base_revision_id, draft_text, "
			"draft_hash, cursor_position_qchar, updated_at_us) VALUES ('bad-link-' || NEW.card_id, "
			"(SELECT document_id FROM cards WHERE id = NEW.card_id), NEW.card_id, 'edit', NEW.id, 'x', "
			"'wrong', 0, 1); END");
	}

	POINT row_point(C_DOCUMENT_PAGE& _Page, std::size_t _nRow)
	{
		const auto Row = _Page.CardList().RowRectDip(_nRow);
		return(POINT{ Row.nLeft + Row.nWidth / 2, Row.nTop + Row.nHeight / 2 });
	}

	void click_row(C_DOCUMENT_PAGE& _Page, std::size_t _nRow, WPARAM _nKeys)
	{
		const POINT At = row_point(_Page, _nRow);
		send_message(_Page.CardListHwnd(), WM_LBUTTONDOWN, MK_LBUTTON | _nKeys, MAKELPARAM(At.x, At.y));
		send_message(_Page.CardListHwnd(), WM_LBUTTONUP, _nKeys, MAKELPARAM(At.x, At.y));
		C_APP_FIXTURE::Pump();
	}

	std::wstring unicode_payload(IDataObject* _pData)
	{
		FORMATETC Format{ CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
		STGMEDIUM Medium{};
		if (_pData->GetData(&Format, &Medium) != S_OK) { return(std::wstring{}); }
		std::wstring Result;
		if (const auto* pText = static_cast<const wchar_t*>(::GlobalLock(Medium.hGlobal)))
		{
			Result = pText;
			::GlobalUnlock(Medium.hGlobal);
		}
		::ReleaseStgMedium(&Medium);
		return(Result);
	}

	// 초안 나이 시계를 갈아 끼운 앱이다(픽스처의 서비스는 private 이라 따로 띄운다).
	class C_CLOCKED_APP final
	{
	public:
		C_CLOCKED_APP(C_APP_FIXTURE& _Fixture, std::function<std::int64_t()> _Clock)
		{
			REQUIRE(pynote::harness::CheckAppIsolation(_Fixture.Locations(), _Fixture.Root()).empty());
			S_APPLICATION_SERVICES Services;
			Services.sSettingsRegistryRoot = _Fixture.Locations().sRegistryRoot;
			Services.nShowCommand = SW_SHOWNOACTIVATE;
			Services.ShowMessage = [](HWND, const std::wstring&, const std::wstring&, UINT) {};
			Services.BringToFront = [](HWND) {};
			Services.AskLeave = [](HWND) { return(E_LEAVE::Cancel); };
			Services.DraftAgeClockUs = std::move(_Clock);
			wchar_t Buffer[32768] = {};
			const DWORD nLength = ::GetEnvironmentVariableW(L"LOCALAPPDATA", Buffer,
				static_cast<DWORD>(std::size(Buffer)));
			if (nLength != 0) { m_sSaved = std::wstring(Buffer, nLength); }
			::SetEnvironmentVariableW(L"LOCALAPPDATA", _Fixture.Locations().LocalAppData.c_str());
			m_App = std::make_unique<CApplication>(Services);
			pynote::platform::S_WIN32_STARTUP_OPTIONS Options;
			Options.sDatabasePath = _Fixture.Locations().Database.native();
			REQUIRE(m_App->Initialize(::GetModuleHandleW(nullptr), Options) ==
				CApplication::E_INITIALIZE_RESULT::Primary);
			C_APP_FIXTURE::Pump();
		}
		~C_CLOCKED_APP()
		{
			m_App->Shutdown();
			m_App.reset();
			C_APP_FIXTURE::Pump();
			::SetEnvironmentVariableW(L"LOCALAPPDATA", m_sSaved ? m_sSaved->c_str() : nullptr);
		}
		C_CLOCKED_APP(const C_CLOCKED_APP&) = delete;
		C_CLOCKED_APP& operator=(const C_CLOCKED_APP&) = delete;

		CApplication& App() { return(*m_App); }

	private:
		std::unique_ptr<CApplication> m_App;
		std::optional<std::wstring> m_sSaved;
	};

	// 닫기 도중의 저장 차례를 DB 트리거가 부르는 함수로 적는다. 부를 때 창 위치가 이미 적혔는지도 본다.
	struct S_CLOSE_LOG
	{
		CApplication* pApp{};
		std::string sGeometryKey;
		std::vector<std::string> Steps;
	};

	void note_step(sqlite3_context* _pContext, int, sqlite3_value** _ppValues)
	{
		auto* pLog = static_cast<S_CLOSE_LOG*>(::sqlite3_user_data(_pContext));
		std::vector<std::uint8_t> Bytes;
		const bool bGeometry = pLog->pApp->Settings().GetBytes(pLog->sGeometryKey, &Bytes) && !Bytes.empty();
		pLog->Steps.push_back(std::string(reinterpret_cast<const char*>(::sqlite3_value_text(_ppValues[0]))) +
			(bGeometry ? "+geometry" : ""));
		::sqlite3_result_null(_pContext);
	}
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_connect_failure_retries_without_second_card
// 와 ::test_link_repeated_failures_reuse_id_and_inactive_pending_is_cleared
TEST_CASE("WTL-CAP-NC-003 a card that failed to connect is reused on retry and replaced once it is deleted", "[finish3-draft][WTL-CAP-NC-003]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const std::string sDocumentId = *Window.DocumentId();
	block_linking(Fixture);
	C_APP_FIXTURE::Type(Window, L"a");
	C_APP_FIXTURE::Type(Window, L"b");
	auto Cards = cards_of(Fixture, sDocumentId);
	REQUIRE(Cards.size() == 1);
	const std::string sPending = Cards[0].sId;
	REQUIRE_FALSE(Window.DocumentPage().HasSession());
	REQUIRE(editor_text(Window) == L"ab");
	Fixture.Execute("DROP TRIGGER block_link");

	SECTION("the cause clears and the same card is connected")
	{
		Fixture.Execute("DELETE FROM drafts WHERE draft_hash = 'wrong'");
		C_APP_FIXTURE::Type(Window, L"c");

		REQUIRE(cards_of(Fixture, sDocumentId).size() == 1);
		REQUIRE(Window.DocumentPage().EditorCardId() == std::optional<std::string>(sPending));
		CHECK(editor_text(Window) == L"abc");
		REQUIRE(Window.DocumentPage().Save());
		CHECK(Fixture.Card(sPending).sBody == "abc");
	}
	SECTION("the waiting card was deleted and a new one takes the text")
	{
		Fixture.Execute("UPDATE cards SET deleted_at_us = 1");
		C_APP_FIXTURE::Type(Window, L"c");

		Cards = cards_of(Fixture, sDocumentId);
		REQUIRE(Cards.size() == 2);
		const auto Replacement = std::find_if(Cards.begin(), Cards.end(),
			[&](const domain::S_CARD& _Card) { return(_Card.sId != sPending); });
		CHECK_FALSE(Replacement->nDeletedAtUs);
		CHECK(Replacement->sBody == "abc");
		CHECK(Window.DocumentPage().EditorCardId() == std::optional<std::string>(Replacement->sId));
		CHECK(Fixture.Card(sPending).nDeletedAtUs.has_value());
	}
	CHECK(Fixture.Messages.empty());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_failed_creation_deletion_undo_and_formatting_do_not_retry
TEST_CASE("WTL-CAP-NC-004 deletion undo and format changes do not retry a failed creation", "[finish3-draft][WTL-CAP-NC-004]")
{
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const std::string sDocumentId = *Window.DocumentId();
	Fixture.Execute("CREATE TRIGGER deny_card BEFORE INSERT ON cards BEGIN SELECT RAISE(ABORT, 'deny'); END");
	C_APP_FIXTURE::Type(Window, L"ab");
	REQUIRE(cards_of(Fixture, sDocumentId).empty());
	Fixture.Execute("DROP TRIGGER deny_card");

	send_message(editor_hwnd(Window), WM_CHAR, 0x08, 1);
	REQUIRE(editor_text(Window) == L"a");
	CHECK(cards_of(Fixture, sDocumentId).empty());
	send_message(editor_hwnd(Window), WM_UNDO, 0, 0);
	REQUIRE(editor_text(Window) == L"ab");
	CHECK(cards_of(Fixture, sDocumentId).empty());
	command(Window, IDM_EDITOR_WRAP);
	Window.DocumentPage().Editor().SetLineSpacing(1.5);
	Window.DocumentPage().Editor().Zoom(1);
	CHECK(cards_of(Fixture, sDocumentId).empty());

	C_APP_FIXTURE::Type(Window, L"c");
	const auto Cards = cards_of(Fixture, sDocumentId);
	REQUIRE(Cards.size() == 1);
	CHECK(Cards[0].sBody == "abc");
}

// 대응 원본: tests/ui/test_card_drag.py 의 text/plain 본문 조회(document_page.py _body_for_drag)
TEST_CASE("WTL-CAP-NC-013 dragging the edited card carries the unsaved editor text", "[finish3-draft][WTL-CAP-NC-013]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocumentId = Fixture.CreateDocument(u8"끌기 문서"_s, 1);
	const std::string sCardId = Fixture.CreateCard(sDocumentId, u8"확정 본문"_s);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(sCardId));
	C_APP_FIXTURE::Type(Window, TYPED);
	C_DOCUMENT_PAGE& Page = Window.DocumentPage();
	REQUIRE(Page.HasDirtySession());

	std::vector<std::wstring> Dragged;
	Page.CardList().SetDragRunner([&](IDataObject* _pData, IDropSource*, DWORD, DWORD* _pEffect)
		{
			Dragged.push_back(unicode_payload(_pData));
			*_pEffect = DROPEFFECT_NONE;
			return(DRAGDROP_S_CANCEL);
		});
	const POINT Start = row_point(Page, 0);
	send_message(Page.CardListHwnd(), WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(Start.x, Start.y));
	send_message(Page.CardListHwnd(), WM_MOUSEMOVE, MK_LBUTTON,
		MAKELPARAM(Start.x + CARD_DRAG_DISTANCE_DIP + 20, Start.y));

	REQUIRE(Dragged.size() == 1);
	// 연 카드의 커서는 본문 끝이라 친 글은 뒤에 붙는다.
	CHECK(Dragged[0] == std::wstring(L"확정 본문") + TYPED);
	CHECK(Dragged[0] == editor_text(Window));
	CHECK(Fixture.Card(sCardId).sBody == u8"확정 본문"_s);
}

// 대응 원본 없음. 원본 _delete_cards(document_page.py:1101~1105)가 묶음 앞에서 한 번만 묻는 것이며 단언하는
// pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-NC-026 deleting several cards asks the leave question once", "[finish3-draft][WTL-CAP-NC-026][WTL-CAP-FI-068]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocumentId = Fixture.CreateDocument(u8"삭제 문서"_s, 1);
	for (int i = 0; i < 3; ++i) { Fixture.CreateCard(sDocumentId, "card " + std::to_string(i)); }
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	C_DOCUMENT_PAGE& Page = Window.DocumentPage();
	Page.SetMultiSelectionEnabled(true);
	click_row(Page, 0, 0);
	click_row(Page, 1, MK_CONTROL);
	click_row(Page, 2, MK_CONTROL);
	REQUIRE(Page.CardList().Projection()->SelectedCardIds().size() == 3);
	C_APP_FIXTURE::Type(Window, TYPED);
	REQUIRE(Page.HasDirtySession());
	// 저장이 실패해야 이탈을 묻는다.
	deny_card_save(Fixture);
	const auto deleted = [&]()
		{
			const auto Cards = cards_of(Fixture, sDocumentId);
			return(std::count_if(Cards.begin(), Cards.end(),
				[](const domain::S_CARD& _Card) { return(_Card.nDeletedAtUs.has_value()); }));
		};

	Fixture.LeaveChoice = E_LEAVE::Cancel;
	send_message(Page.CardListHwnd(), WM_KEYDOWN, VK_DELETE, 0);
	C_APP_FIXTURE::Pump();
	CHECK(Fixture.nLeaveAsks == 1);
	CHECK(deleted() == 0);
	CHECK(Page.HasDirtySession());

	Fixture.LeaveChoice = E_LEAVE::Discard;
	send_message(Page.CardListHwnd(), WM_KEYDOWN, VK_DELETE, 0);
	C_APP_FIXTURE::Pump();
	CHECK(Fixture.nLeaveAsks == 2);
	CHECK(deleted() == 3);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_real_window_close_cleans_empty_after_state_save_and_restarts_blank
// 남은 초안 행은 원본을 같은 순서로 돌려 관측했다(probes/finish3_draft_nc033.py): 카드만 지워지고 행은
// 남으며, 재기동은 그 행을 한 번 묻고 빈 편집면을 연다.
TEST_CASE("WTL-CAP-NC-033 closing deletes a saved empty card, keeps its leftover draft and restarts blank", "[finish3-draft][WTL-CAP-NC-033]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocumentId = Fixture.CreateDocument(u8"빈 카드 문서"_s, 1);
	const std::string sCardId = Fixture.CreateCard(sDocumentId, u8"비울 확정 본문"_s);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(sCardId));
	send_message(editor_hwnd(Window), EM_SETSEL, 0, -1);
	send_message(editor_hwnd(Window), WM_CHAR, 0x08, 1);
	REQUIRE(Window.DocumentPage().Save());
	REQUIRE(Fixture.Card(sCardId).sBody.empty());
	C_APP_FIXTURE::Type(Window, L"x");
	REQUIRE(Window.DocumentPage().Protect());
	send_message(editor_hwnd(Window), WM_UNDO, 0, 0);
	REQUIRE_FALSE(Window.DocumentPage().HasDirtySession());
	REQUIRE(Fixture.Drafts(sDocumentId).size() == 1);

	send_message(Window.m_hWnd, WM_CLOSE, 0, 0);
	C_APP_FIXTURE::Pump();
	// 마지막 창이 닫히면 앱의 DB 는 닫힌다 - 앱을 내린 뒤 새로 열어 읽는다.
	Fixture.Stop();
	Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
		{
			domain::S_CARD Card;
			REQUIRE(_Repositories.GetCard(sCardId, &Card) == storage::E_REPO_RESULT::Ok);
			CHECK(Card.nDeletedAtUs.has_value());
			std::vector<domain::S_DRAFT> Left;
			REQUIRE(_Repositories.ListDrafts(sDocumentId, &Left) == storage::E_REPO_RESULT::Ok);
			REQUIRE(Left.size() == 1);
			CHECK(Left[0].sCardId == std::optional<std::string>(sCardId));
			CHECK(Left[0].sDraftText == "x");
		});

	std::vector<std::string> Asked;
	Fixture.OnAskRecovery = [&Asked](const application::S_DRAFT_RECOVERY_CANDIDATE& _Candidate,
		C_DOCUMENT_PAGE::E_RECOVERY_CONTEXT)
		{
			Asked.push_back(_Candidate.Draft.sDraftText);
			return(application::E_DRAFT_DISPOSITION::Later);
		};
	Fixture.Start();
	REQUIRE(Fixture.WindowCount() == 1);
	CHECK(Asked == std::vector<std::string>{ "x" });
	CHECK_FALSE(Fixture.Window(0).DocumentPage().HasSession());
	CHECK(editor_text(Fixture.Window(0)).empty());
	CHECK(Fixture.Messages.empty());
}

// 대응 원본: tests/ui/test_multiwindow.py::test_real_window_close_cleans_empty_after_state_save_and_restarts_blank
// (persist-ui -> save-workspace -> cleanup). 창 위치는 main_window.py:434 에서 그 사이다.
TEST_CASE("WTL-CAP-PL-022 closing saves the page state, then the workspace, then geometry, then cleans up", "[finish3-draft][WTL-CAP-PL-022]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocumentId = Fixture.CreateDocument(u8"닫기 문서"_s, 1);
	const std::string sCardId = Fixture.CreateCard(sDocumentId, u8"비울 확정 본문"_s);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(sCardId));
	send_message(editor_hwnd(Window), EM_SETSEL, 0, -1);
	send_message(editor_hwnd(Window), WM_CHAR, 0x08, 1);
	REQUIRE(Window.DocumentPage().Save());

	S_CLOSE_LOG Log;
	Log.pApp = &Fixture.App();
	Log.sGeometryKey = pynote::shell::WindowGeometryKey(Window.WorkspaceId());
	std::vector<std::uint8_t> Bytes;
	REQUIRE_FALSE((Fixture.App().Settings().GetBytes(Log.sGeometryKey, &Bytes) && !Bytes.empty()));
	REQUIRE(::sqlite3_create_function_v2(Fixture.App().Database().Handle(), "note_step", 1, SQLITE_UTF8,
		&Log, &note_step, nullptr, nullptr, nullptr) == SQLITE_OK);
	for (const char* pszEvent : { "INSERT", "UPDATE" })
	{
		const std::string sEvent = pszEvent;
		Fixture.Execute("CREATE TEMP TRIGGER log_page_" + sEvent + " AFTER " + sEvent +
			" ON main.document_ui_states BEGIN SELECT note_step('page'); END");
		Fixture.Execute("CREATE TEMP TRIGGER log_window_" + sEvent + " AFTER " + sEvent +
			" ON main.workspace_windows BEGIN SELECT note_step('workspace'); END");
	}
	Fixture.Execute("CREATE TEMP TRIGGER log_cleanup AFTER UPDATE OF deleted_at_us ON main.cards "
		"BEGIN SELECT note_step('cleanup'); END");

	send_message(Window.m_hWnd, WM_CLOSE, 0, 0);
	C_APP_FIXTURE::Pump();

	REQUIRE(Log.Steps.size() >= 3);
	CHECK(Log.Steps[0] == "page");
	CHECK(Log.Steps[1] == "workspace");
	CHECK(Log.Steps[2] == "cleanup+geometry");
}

// 대응 원본 없음. 설계 S7 의 "첫 Ctrl+S 또는 닫기 자동 저장" 가운데 뒤쪽이며 단언하는 pytest node ID 는
// 존재하지 않는다.
TEST_CASE("WTL-CAP-FB-012 the automatic save on closing writes a pending file for the first time", "[finish3-draft][WTL-CAP-FB-012]")
{
	const bool bCloseWindow = GENERATE(false, true);
	CAPTURE(bCloseWindow);
	C_APP_FIXTURE Fixture;
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	const fs::path Path = Fixture.Root() / L"빈파일.txt";
	{
		std::ofstream Output(Path, std::ios::binary);
		REQUIRE(Output.is_open());
	}
	const auto file_bytes = [&Path]()
		{
			std::ifstream Input(Path, std::ios::binary);
			return(std::string(std::istreambuf_iterator<char>(Input), std::istreambuf_iterator<char>()));
		};
	REQUIRE(Window.OpenFilePath(fs::canonical(Path).native()));
	C_APP_FIXTURE::Type(Window, L"첫 카드");
	C_APP_FIXTURE::Pump();
	const auto sCardId = Window.DocumentPage().EditorCardId();
	REQUIRE(sCardId);
	REQUIRE(Window.DocumentPage().HasDirtySession());
	REQUIRE(file_bytes().empty());

	if (bCloseWindow)
	{
		send_message(Window.m_hWnd, WM_CLOSE, 0, 0);
		C_APP_FIXTURE::Pump();
	}
	else { command(Window, IDM_BACK); }

	CHECK(file_bytes() == u8"첫 카드"_s);
	CHECK(Fixture.nLeaveAsks == 0);
	CHECK(Fixture.Messages.empty());
	Fixture.Stop();
	Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
		{
			domain::S_CARD Card;
			REQUIRE(_Repositories.GetCard(*sCardId, &Card) == storage::E_REPO_RESULT::Ok);
			CHECK(Card.sBody == u8"첫 카드"_s);
			domain::S_FILE_BINDING Binding;
			REQUIRE(_Repositories.GetFileBinding(*sCardId, &Binding) == storage::E_REPO_RESULT::Ok);
			CHECK(Binding.sSyncedHash.has_value());
		});
}

// 대응 원본: tests/ui/test_multiwindow.py 의 문서 변경 전파(main_window.py apply_document_change 가 만들어
// 둔 문서 목록을 먼저 다시 읽는다)
TEST_CASE("WTL-CAP-FI-039 an open document list follows a change made in another window", "[finish3-draft][WTL-CAP-FI-039]")
{
	C_APP_FIXTURE Fixture;
	const std::string sFirst = Fixture.CreateDocument(u8"첫 창 문서"_s, 1);
	const std::string sSecond = Fixture.CreateDocument(u8"둘째 창 문서"_s, 1);
	const std::string sSpare = Fixture.CreateDocument(u8"보관할 문서"_s, 1);
	save_workspaces(Fixture, { sFirst, sSecond });
	Fixture.Start();
	REQUIRE(Fixture.WindowCount() == 2);
	command(Fixture.Window(0), IDM_DOCUMENT_LIST);
	auto& Navigator = Fixture.Window(0).DocumentList().Navigator();
	const auto listed = [&]()
		{
			const auto Ids = Navigator.VisibleDocumentIds();
			return(std::find(Ids.begin(), Ids.end(), sSpare) != Ids.end());
		};
	REQUIRE(listed());
	command(Fixture.Window(1), IDM_DOCUMENT_LIST);

	REQUIRE(Fixture.Window(1).DocumentList().Navigator().ArchiveDocument(sSpare).bOk);
	C_APP_FIXTURE::Pump();

	CHECK(Fixture.Window(0).DocumentList().IsVisible());
	CHECK_FALSE(listed());
}

// 대응 원본: tests/ui/test_cards_list.py 의 도구 설명 문구(card_model.py:142~146). 완전 삭제부터 목록까지를
// 잇는 pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-NC-025 purging a split sibling shows the loss in the list tooltip", "[finish3-draft][WTL-CAP-NC-025]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocumentId = Fixture.CreateDocument(u8"분리 문서"_s, 1);
	Fixture.Start();
	CApplication& App = Fixture.App();
	const std::string sAlone = Fixture.CreateCard(sDocumentId, "alone");
	std::vector<domain::S_CARD> Split;
	REQUIRE(App.CardService().CreateCards(sDocumentId, "one\n\ntwo", domain::E_CAPTURE_OPERATION_SOURCE::Paste,
		true, std::nullopt, &Split) == application::E_CARD_SERVICE_RESULT::Ok);
	REQUIRE(Split.size() == 2);
	REQUIRE(App.PublishDocumentChange(sDocumentId));
	C_CARD_LIST& List = Fixture.Window(0).DocumentPage().CardList();
	const auto marked = [&List](const std::string& _sCardId)
		{
			const auto nRow = List.Projection()->RowForCard(_sCardId);
			REQUIRE(nRow);
			return(List.TooltipTextForRow(*nRow).find(L"형제 카드 purge로 작업 원문 재구성 불가") !=
				std::wstring::npos);
		};
	REQUIRE(*Fixture.Window(0).DocumentId() == sDocumentId);
	REQUIRE_FALSE(marked(Split[1].sId));

	domain::S_CARD Deleted;
	REQUIRE(App.CardService().SoftDelete(Split[0].sId, std::nullopt, false, std::nullopt, &Deleted) ==
		application::E_CARD_SERVICE_RESULT::Ok);
	application::C_PURGE_SERVICE Purge(App.Database(), App.Repositories(), []()
		{
			return(std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::system_clock::now().time_since_epoch()).count());
		});
	application::S_PURGE_RESULT Result;
	REQUIRE(Purge.PurgeCard(Split[0].sId, 0, &Result) == application::E_PURGE_RESULT::Ok);
	REQUIRE(App.PublishDocumentChange(sDocumentId));

	CHECK(marked(Split[1].sId));
	CHECK_FALSE(marked(sAlone));
}

// 대응 원본: tests/ui/test_multiwindow.py::test_create_window_continues_when_quiet_protection_raises
// 초안 나이 시계가 예외를 내면 보호가 예외로 빠져나온다.
TEST_CASE("WTL-CAP-PL-010 a protection that throws is isolated and the other windows are still protected", "[finish3-draft][WTL-CAP-PL-010]")
{
	C_APP_FIXTURE Fixture;
	std::vector<std::string> Documents;
	std::vector<std::string> Cards;
	for (int i = 0; i < 2; ++i)
	{
		Documents.push_back(Fixture.CreateDocument("doc " + std::to_string(i), 1));
		Cards.push_back(Fixture.CreateCard(Documents.back(), u8"확정 본문"_s));
	}
	save_workspaces(Fixture, Documents);
	bool bThrowOnce = false;
	int nThrown = 0;
	C_CLOCKED_APP Clocked(Fixture, [&]() -> std::int64_t
		{
			if (bThrowOnce)
			{
				bThrowOnce = false;
				++nThrown;
				throw std::runtime_error("injected clock");
			}
			return(0);
		});
	const auto& Windows = Clocked.App().Windows();
	REQUIRE(Windows.size() == 2);
	for (std::size_t i = 0; i < 2; ++i)
	{
		REQUIRE(Windows[i]->OpenCard(Cards[i]));
		C_APP_FIXTURE::Type(*Windows[i], TYPED);
	}
	std::vector<domain::S_DRAFT> Drafts;
	REQUIRE(Clocked.App().Repositories().ListDrafts(Documents[1], &Drafts) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Drafts.empty());
	bThrowOnce = true;

	REQUIRE_NOTHROW(Clocked.App().CreateMainWindow());

	CHECK(nThrown == 1);
	CHECK(Clocked.App().Windows().size() == 3);
	REQUIRE(Clocked.App().Repositories().ListDrafts(Documents[1], &Drafts) == storage::E_REPO_RESULT::Ok);
	REQUIRE(Drafts.size() == 1);
	CHECK(Drafts[0].sDraftText.find(TYPED_UTF8) != std::string::npos);
}

// 대응 원본: tests/ui/test_file_open_save.py 의 두 번째 실행 열기(app.py open_path:680~682)
TEST_CASE("WTL-CAP-PL-010 a file open request protects the other windows before activating the owner", "[finish3-draft][WTL-CAP-PL-010]")
{
	C_APP_FIXTURE Fixture;
	const std::string sOwner = Fixture.CreateDocument(u8"결속 문서"_s, 1);
	const std::string sOther = Fixture.CreateDocument(u8"편집 문서"_s, 1);
	const std::string sCardId = Fixture.CreateCard(sOther, u8"확정 본문"_s);
	save_workspaces(Fixture, { sOwner, sOther });
	Fixture.Start();
	REQUIRE(Fixture.WindowCount() == 2);
	const fs::path Path = Fixture.Root() / L"열 파일.txt";
	{
		std::ofstream Output(Path, std::ios::binary);
		Output << "bound body";
	}
	REQUIRE(Fixture.Window(0).OpenFilePath(fs::canonical(Path).native()));
	C_APP_FIXTURE::Pump();
	REQUIRE(Fixture.Window(1).OpenCard(sCardId));
	// 고치는 창이 포커스를 갖고 있으면 창 전환만으로 초안이 적힌다. 포커스를 소유 창에 둔 채 써서
	// 열기 요청의 보호만 남긴다.
	const HWND hOwnerEditor = Fixture.Window(0).DocumentPage().EditorHwnd();
	::SetFocus(hOwnerEditor);
	C_APP_FIXTURE::Pump();
	REQUIRE(::GetFocus() == hOwnerEditor);
	C_APP_FIXTURE::Type(Fixture.Window(1), TYPED);
	REQUIRE(::GetFocus() == hOwnerEditor);
	REQUIRE(Fixture.Drafts(sOther).empty());
	Fixture.Fronted.clear();
	// 창을 앞으로 올리는 첫 순간에 이미 초안이 적혀 있어야 한다.
	std::optional<bool> bProtectedFirst;
	Fixture.OnBringToFront = [&](HWND)
		{
			if (!bProtectedFirst) { bProtectedFirst = !Fixture.Drafts(sOther).empty(); }
		};

	REQUIRE(Fixture.App().OpenPath(fs::canonical(Path).native()));

	CHECK(bProtectedFirst == std::optional<bool>(true));
	REQUIRE_FALSE(Fixture.Fronted.empty());
	CHECK(std::all_of(Fixture.Fronted.begin(), Fixture.Fronted.end(),
		[&](HWND _hFronted) { return(_hFronted == Fixture.Window(0).m_hWnd); }));
	const auto Drafts = Fixture.Drafts(sOther);
	REQUIRE(Drafts.size() == 1);
	CHECK(Drafts[0].sDraftText.find(TYPED_UTF8) != std::string::npos);
	CHECK(Fixture.Window(1).DocumentPage().HasDirtySession());
}

// 대응 원본 없음. card_editor.py _sync_session:969~972 의 실패 latch 해제이며 단언하는 pytest node ID 는
// 존재하지 않는다.
TEST_CASE("finish3 draft undoing to the saved text clears the card save failure status", "[finish3-draft]")
{
	C_APP_FIXTURE Fixture;
	const std::string sDocumentId = Fixture.CreateDocument(u8"실패 문서"_s, 1);
	const std::string sCardId = Fixture.CreateCard(sDocumentId, u8"확정 본문"_s);
	Fixture.Start();
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(Window.OpenCard(sCardId));
	C_APP_FIXTURE::Type(Window, L"x");
	deny_card_save(Fixture);
	REQUIRE_FALSE(Window.DocumentPage().Save());
	C_APP_FIXTURE::Type(Window, L"y");
	REQUIRE(footer_text(Window).find(L"저장 실패") != std::wstring::npos);

	while (Window.DocumentPage().HasDirtySession() &&
		::SendMessageW(editor_hwnd(Window), EM_CANUNDO, 0, 0) != 0)
	{
		send_message(editor_hwnd(Window), WM_UNDO, 0, 0);
	}

	REQUIRE_FALSE(Window.DocumentPage().HasDirtySession());
	CHECK_FALSE(Window.DocumentPage().HasSaveFailed());
	CHECK(footer_text(Window) == L"저장됨");
	const std::wstring sStatus = C_APP_FIXTURE::StatusText(Window);
	CHECK(sStatus.find(L"모든 변경 저장됨") != std::wstring::npos);
	CHECK(sStatus.find(L"저장 실패") == std::wstring::npos);
}
