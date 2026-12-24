#include <catch_amalgamated.hpp>

#include "pynote/harness/app_fixture.h"

#include "CCardList.h"
#include "CTextEditor.h"
#include "Resource.h"
#include "pynote/harness/win32_harness.h"

#include <shlobj_core.h>

// windows.h 의 CreateEvent 매크로가 repositories.h 의 멤버 이름을 바꾸기 전에 걷는다.
#ifdef CreateEvent
#undef CreateEvent
#endif

#include "pynote/core/application/import_controller.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <vector>

// 앱 창의 "파일 가져오기" 메뉴와 편집면 파일 드롭의 배선이다. 파일 선택과 상자는 픽스처 대역이고
// 작업 스레드·컨트롤러·저장소는 제품 그대로다.

namespace
{
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::C_DEBUG_OUTPUT_CAPTURE;
	using pynote::harness::send_message;
	using pynote::harness::wait_until;
	using pynote::harness::literals::operator""_s;

	constexpr int ID_IMPORT_BROWSE = 4102;
	constexpr UINT WM_IMPORT_DELIVER = WM_APP + 1;
	constexpr UINT WM_RETIRE_WINDOWS = WM_APP + 21;
	constexpr wchar_t DISCARD_LOG[] = L"종료 중인 가져오기 준비 결과를 폐기합니다: window=window-0";

	struct S_SEED
	{
		std::string sDocumentId;
		std::vector<std::string> CardIds;
	};

	// 창마다 문서 하나를 갖게 띄운다(창 ID = "window-N", 창 순서 = 인자 순서).
	std::vector<S_SEED> start_windows(C_APP_FIXTURE& _Fixture, std::size_t _nWindows, std::size_t _nCards = 1)
	{
		std::vector<S_SEED> Seeds;
		for (std::size_t i = 0; i < _nWindows; ++i)
		{
			Seeds.push_back({ _Fixture.CreateDocument(u8"문서 "_s + std::to_string(i), 1), {} });
		}
		_Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
		{
			for (std::size_t i = 0; i < Seeds.size(); ++i)
			{
				domain::S_WORKSPACE_WINDOW Saved;
				REQUIRE(_Repositories.SaveWorkspaceWindow("window-" + std::to_string(i),
					{ Seeds[i].sDocumentId }, Seeds[i].sDocumentId, &Saved) == storage::E_REPO_RESULT::Ok);
			}
		});
		_Fixture.Start();
		REQUIRE(_Fixture.WindowCount() == _nWindows);
		for (std::size_t i = 0; i < _nWindows; ++i)
		{
			for (std::size_t n = 0; n < _nCards; ++n)
			{
				Seeds[i].CardIds.push_back(
					_Fixture.CreateCard(Seeds[i].sDocumentId, u8"먼저 있던 카드 "_s + std::to_string(n)));
			}
			REQUIRE(_Fixture.Window(i).DocumentPage().Refresh());
		}
		return(Seeds);
	}

	std::filesystem::path write_file(const C_APP_FIXTURE& _Fixture, const wchar_t* _pszName,
		const std::string& _sBytes)
	{
		const std::filesystem::path Path = _Fixture.Root() / _pszName;
		std::ofstream Output(Path, std::ios::binary | std::ios::trunc);
		Output << _sBytes;
		Output.close();
		REQUIRE(Output.good());
		return(Path);
	}

	std::vector<domain::S_CARD> imported_cards(storage::C_REPOSITORIES& _Repositories,
		const std::string& _sDocumentId)
	{
		std::vector<domain::S_CARD> Cards;
		REQUIRE(_Repositories.ListCards(_sDocumentId, &Cards) == storage::E_REPO_RESULT::Ok);
		std::erase_if(Cards, [](const domain::S_CARD& _Card)
		{
			return(_Card.eSource != domain::E_CARD_SOURCE::Import);
		});
		return(Cards);
	}

	// 앱을 내린 뒤 디스크에 남은 가져오기 카드 수다(종료 경로는 실행 중 저장소를 걷는다).
	std::size_t imported_after_stop(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
	{
		_Fixture.Stop();
		std::size_t nCount = 0;
		_Fixture.WithDatabase([&](storage::C_DATABASE&, storage::C_REPOSITORIES& _Repositories)
		{
			nCount = imported_cards(_Repositories, _sDocumentId).size();
		});
		return(nCount);
	}

	void start_import(C_APP_FIXTURE& _Fixture, C_MAIN& _Window, const std::filesystem::path& _Path)
	{
		const std::u8string sPath = _Path.u8string();
		_Fixture.App().ImportController()->StartImport(_Window.WorkspaceId(), _Window.DocumentId(),
			std::string(reinterpret_cast<const char*>(sPath.data()), sPath.size()));
	}

	// 남은 요청이 없을 때까지 메시지를 돌린다.
	bool deliver(C_APP_FIXTURE& _Fixture)
	{
		const auto* pController = _Fixture.App().ImportController();
		const bool bDone = wait_until([pController]() { return(pController->PendingCount() == 0); },
			std::chrono::seconds(5));
		C_APP_FIXTURE::Pump();
		return(bDone);
	}

	// 작업 스레드의 결과가 큐에 닿을 때까지 디스패치하지 않고 기다린다.
	bool wait_queued()
	{
		HWND hHost = nullptr;
		DWORD nProcess = 0;
		do
		{
			hHost = ::FindWindowExW(HWND_MESSAGE, hHost, L"NoteExImportWorkerHost", nullptr);
			::GetWindowThreadProcessId(hHost, &nProcess);
		} while (hHost && nProcess != ::GetCurrentProcessId());
		if (!hHost) { return(false); }
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		MSG Message{};
		while (std::chrono::steady_clock::now() < Deadline)
		{
			if (::PeekMessageW(&Message, hHost, WM_IMPORT_DELIVER, WM_IMPORT_DELIVER, PM_NOREMOVE))
			{
				return(true);
			}
			::Sleep(1);
		}
		return(false);
	}

	// 닫힌 창의 은퇴만 처리한다 - 가져오기 결과는 큐에 남긴다.
	void retire_closed_windows()
	{
		MSG Message{};
		while (::PeekMessageW(&Message, C_APP_FIXTURE::Dispatcher(), WM_RETIRE_WINDOWS, WM_RETIRE_WINDOWS,
			PM_REMOVE))
		{
			::DispatchMessageW(&Message);
		}
	}

	std::function<void(HWND)> g_OnDialog;

	HWND find_import_dialog()
	{
		HWND hFound = nullptr;
		::EnumThreadWindows(::GetCurrentThreadId(), [](HWND _hWnd, LPARAM _lParam) -> BOOL
		{
			wchar_t szClass[16]{};
			wchar_t szText[32]{};
			::GetClassNameW(_hWnd, szClass, 16);
			::GetWindowTextW(_hWnd, szText, 32);
			if (std::wstring(szClass) != L"#32770" || std::wstring(szText) != L"파일 가져오기") { return(TRUE); }
			*reinterpret_cast<HWND*>(_lParam) = _hWnd;
			return(FALSE);
		}, reinterpret_cast<LPARAM>(&hFound));
		return(hFound);
	}

	void CALLBACK dialog_timer(HWND, UINT, UINT_PTR _nTimer, DWORD)
	{
		const HWND hDialog = find_import_dialog();
		if (!hDialog) { return; }
		::KillTimer(nullptr, _nTimer);
		g_OnDialog(hDialog);
		// 대화 상자가 남으면 모달 루프가 끝나지 않는다.
		if (::IsWindow(hDialog)) { ::SendMessageW(hDialog, WM_CLOSE, 0, 0); }
	}

	// 파일 메뉴의 가져오기 명령을 보내고, 대화 상자의 모달 루프 안에서 _Action 을 한 번 실행한다.
	// _Action 은 창 프로시저 아래에서 돌므로 던지는 단언(REQUIRE)을 쓰지 않는다.
	void import_from_menu(C_MAIN& _Window, const std::function<void(HWND)>& _Action)
	{
		bool bShown = false;
		g_OnDialog = [&](HWND _hDialog) { bShown = true; _Action(_hDialog); };
		const UINT_PTR nTimer = ::SetTimer(nullptr, 0, 10, &dialog_timer);
		send_message(_Window.m_hWnd, WM_COMMAND, IDM_IMPORT_TEXT, 0);
		::KillTimer(nullptr, nTimer);
		g_OnDialog = {};
		REQUIRE(bShown);
	}

	void press_button(HWND _hDialog, int _nId)
	{
		::SendMessageW(_hDialog, WM_COMMAND, MAKEWPARAM(_nId, BN_CLICKED), 0);
	}

	// 탐색기가 끄는 것과 같은 CF_HDROP 개체다.
	CComPtr<IDataObject> file_drag_data(const std::vector<std::filesystem::path>& _Paths)
	{
		std::wstring sList;
		for (const auto& Path : _Paths)
		{
			sList += Path.wstring();
			sList.push_back(L'\0');
		}
		sList.push_back(L'\0');
		const HGLOBAL hMemory = ::GlobalAlloc(GHND, sizeof(DROPFILES) + sList.size() * sizeof(wchar_t));
		REQUIRE(hMemory != nullptr);
		auto* pHeader = static_cast<DROPFILES*>(::GlobalLock(hMemory));
		pHeader->pFiles = sizeof(DROPFILES);
		pHeader->fWide = TRUE;
		std::memcpy(pHeader + 1, sList.data(), sList.size() * sizeof(wchar_t));
		::GlobalUnlock(hMemory);
		CComPtr<IDataObject> pData;
		REQUIRE(SUCCEEDED(::SHCreateDataObject(nullptr, 0, nullptr, nullptr, IID_PPV_ARGS(&pData))));
		FORMATETC Format{ CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
		STGMEDIUM Medium{};
		Medium.tymed = TYMED_HGLOBAL;
		Medium.hGlobal = hMemory;
		REQUIRE(SUCCEEDED(pData->SetData(&Format, &Medium, TRUE)));
		return(pData);
	}
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_menu_import_from_real_controller_reaches_the_window_consumer
TEST_CASE("PLAN-W7-0047 a file imported from the menu is published and revealed without touching the edit session", "[W7-import][PLAN-W7-0047][WTL-CAP-PL-013]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 1, 30);
	C_MAIN& Window = Fixture.Window(0);
	C_DOCUMENT_PAGE& Page = Window.DocumentPage();
	Page.SetSortMode(domain::E_CARD_LIST_SORT_MODE::Capture);
	REQUIRE(Window.OpenCard(Seeds[0].CardIds[12]));
	Fixture.Type(Window, L" 편집 중");
	REQUIRE(Page.HasDirtySession());
	const std::wstring sBefore = Page.Editor().PlainText();
	Fixture.sPickedImportFile = write_file(Fixture, L"end-to-end.txt", u8"실제 경로로 가져온 카드"_s).wstring();
	std::vector<std::string> Published;
	Fixture.App().ChangeBus().Subscribe([&](const std::string& _sId) { Published.push_back(_sId); });
	HWND hDialog = nullptr;

	import_from_menu(Window, [&](HWND _hDialog)
	{
		hDialog = _hDialog;
		CHECK(::GetWindow(_hDialog, GW_OWNER) == Window.m_hWnd);
		// 파일을 고르지 않은 확정은 경고만 낸다.
		press_button(_hDialog, IDOK);
		press_button(_hDialog, ID_IMPORT_BROWSE);
		press_button(_hDialog, IDOK);
	});
	REQUIRE(deliver(Fixture));

	CHECK(Fixture.PickOwners == std::vector<HWND>{ hDialog });
	REQUIRE(Fixture.Messages.size() == 1);
	CHECK(Fixture.Messages[0].hParent == hDialog);
	CHECK(Fixture.Messages[0].nIcon == MB_ICONWARNING);
	const auto Cards = imported_cards(Fixture.App().Repositories(), Seeds[0].sDocumentId);
	REQUIRE(Cards.size() == 1);
	CHECK(Cards[0].sBody == u8"실제 경로로 가져온 카드"_s);
	CHECK(Published == std::vector<std::string>{ Seeds[0].sDocumentId });
	C_CARD_LIST& List = Page.CardList();
	CHECK(List.Projection()->CurrentCardId() == Cards[0].sId);
	const auto nRow = List.Projection()->RowForCard(Cards[0].sId);
	REQUIRE(nRow);
	CHECK(List.RowRectDip(*nRow).nTop < List.ViewportHeightDip());
	CHECK(List.RowRectDip(*nRow).Bottom() > 0);
	CHECK(Page.HasDirtySession());
	CHECK(Page.Editor().PlainText() == sBefore);
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_menu_import_hidden_by_filter_keeps_selection_and_filter
TEST_CASE("PLAN-W7-0035 an import hidden by the source filter keeps the selection, scroll and filter", "[W7-import][PLAN-W7-0035]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 1, 30);
	C_DOCUMENT_PAGE& Page = Fixture.Window(0).DocumentPage();
	Page.SetSortMode(domain::E_CARD_LIST_SORT_MODE::Capture);
	Page.SetSourceFilter(domain::E_CARD_SOURCE::Typing);
	REQUIRE(Page.RevealCard(Seeds[0].CardIds[20]));
	const int nScroll = Page.CardList().ScrollOffsetDip();
	REQUIRE(nScroll > 0);

	start_import(Fixture, Fixture.Window(0), write_file(Fixture, L"hidden.txt", u8"필터에 숨은 가져오기"_s));
	REQUIRE(deliver(Fixture));

	CHECK(imported_cards(Fixture.App().Repositories(), Seeds[0].sDocumentId).size() == 1);
	CHECK(Page.CardList().Projection()->CurrentCardId() == Seeds[0].CardIds[20]);
	CHECK(Page.CardList().ScrollOffsetDip() == nScroll);
	CHECK(Page.SourceFilter() == domain::E_CARD_SOURCE::Typing);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_import_failure_routes_modal_only_to_live_request_window[file_preparation-live]
TEST_CASE("PLAN-W7-0056 a failed import shows one critical box on the request window", "[W7-import][PLAN-W7-0056]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 2);
	C_MAIN& Requester = Fixture.Window(0);

	start_import(Fixture, Requester, Fixture.Root() / L"missing.txt");
	REQUIRE(deliver(Fixture));

	REQUIRE(Fixture.Messages.size() == 1);
	CHECK(Fixture.Messages[0].hParent == Requester.m_hWnd);
	CHECK(Fixture.Messages[0].sTitle == L"가져오기 실패");
	CHECK(Fixture.Messages[0].sText ==
		L"파일을 가져올 수 없습니다. 파일을 읽을 수 있는지, 가져올 내용이 비어 있지 않은지 확인하세요.");
	CHECK(Fixture.Messages[0].nIcon == MB_ICONERROR);
	CHECK(imported_cards(Fixture.App().Repositories(), Seeds[0].sDocumentId).empty());
}

// 대응 원본: tests/ui/test_multiwindow.py::test_pending_import_survives_destroyed_request_window_and_refreshes_new_owner
TEST_CASE("PLAN-W7-0054 an import outlives its closed request window and reaches the new owner window", "[W7-import][PLAN-W7-0054]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 2);
	C_DEBUG_OUTPUT_CAPTURE Output;
	C_MAIN& Source = Fixture.Window(0);
	C_MAIN& Receiver = Fixture.Window(1);
	start_import(Fixture, Source, write_file(Fixture, L"pending.txt", u8"닫힌 요청 창 뒤에도 저장될 카드"_s));
	start_import(Fixture, Source, Fixture.Root() / L"missing.txt");

	send_message(Source.m_hWnd, WM_CLOSE, 0, 0);
	retire_closed_windows();
	REQUIRE(Fixture.WindowCount() == 1);
	REQUIRE(Fixture.App().OpenDocument(Receiver.Token(), Seeds[0].sDocumentId));
	REQUIRE(deliver(Fixture));

	const auto Cards = imported_cards(Fixture.App().Repositories(), Seeds[0].sDocumentId);
	REQUIRE(Cards.size() == 1);
	const auto* pList = Receiver.DocumentPage().CardList().Projection();
	CHECK(pList->RowForCard(Cards[0].sId).has_value());
	CHECK(pList->CurrentCardId() != Cards[0].sId);
	// 닫힌 요청 창의 실패는 상자 없이 기록만 한다.
	CHECK(Fixture.Messages.empty());
	CHECK(Output.Contains(L"닫힌 요청 창의 가져오기 실패를 기록합니다: window=window-0"));
}

// 대응 원본: tests/ui/test_multiwindow.py::test_last_window_close_discards_pending_import_but_non_last_close_preserves_it[last-window]
TEST_CASE("PLAN-W7-0070 closing the last window discards the pending import", "[W7-import][PLAN-W7-0070][WTL-CAP-FI-122]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 1);
	C_DEBUG_OUTPUT_CAPTURE Output;
	start_import(Fixture, Fixture.Window(0), write_file(Fixture, L"last.txt", u8"버려질 카드"_s));
	// 결과가 창 은퇴보다 먼저 큐에 있어야 저장소가 걷히기 전에 처리된다.
	REQUIRE(wait_queued());

	send_message(Fixture.Window(0).m_hWnd, WM_CLOSE, 0, 0);
	C_APP_FIXTURE::Pump();

	CHECK(Output.Contains(DISCARD_LOG));
	CHECK(Fixture.Messages.empty());
	CHECK(imported_after_stop(Fixture, Seeds[0].sDocumentId) == 0);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_shutdown_does_not_wait_for_or_commit_pending_import
TEST_CASE("PLAN-W7-0065 application shutdown discards the pending import", "[W7-import][PLAN-W7-0065][WTL-CAP-FI-122]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 2);
	C_DEBUG_OUTPUT_CAPTURE Output;
	start_import(Fixture, Fixture.Window(0), write_file(Fixture, L"shutdown.txt", u8"버려질 카드"_s));
	REQUIRE(wait_queued());
	bool bDispatches = true;

	SECTION("끝내기 메뉴") { send_message(Fixture.Window(0).m_hWnd, WM_COMMAND, IDM_EXIT, 0); }
	SECTION("세션 종료") { send_message(Fixture.Window(0).m_hWnd, WM_ENDSESSION, TRUE, 0); }
	// 앱 내리기는 작업 스레드 창까지 걷으므로 큐의 결과는 처리기를 만나지 않는다.
	SECTION("앱 내리기") { Fixture.App().Shutdown(); bDispatches = false; }

	CHECK(Fixture.App().ImportController()->IsShuttingDown());
	C_APP_FIXTURE::Pump();
	CHECK(Output.Contains(DISCARD_LOG) == bDispatches);
	CHECK(Fixture.Messages.empty());
	CHECK(imported_after_stop(Fixture, Seeds[0].sDocumentId) == 0);
}

// 대응 원본: 없음. 원본 드롭 시험은 페이지 단독이고 이것은 앱 창의 버스·상자 배선을 본다. pytest node ID 는 존재하지 않는다.
TEST_CASE("W7 a file drop on the app window creates cards, publishes and reports the bad file once", "[W7-import][WTL-CAP-FI-078]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 1);
	C_MAIN& Window = Fixture.Window(0);
	const auto Good = write_file(Fixture, L"good.txt", u8"끌어 놓은 카드"_s);
	const auto Blank = write_file(Fixture, L"blank.txt", " ");
	std::vector<std::string> Published;
	Fixture.App().ChangeBus().Subscribe([&](const std::string& _sId) { Published.push_back(_sId); });
	// 실패하는 파일을 앞에 둔다 - 실패 뒤에도 다음 파일을 가져온다.
	const CComPtr<IDataObject> pData = file_drag_data({ Blank, Good });
	IDropTarget* pTarget = Window.DocumentPage().Editor().DropTargetForTest();
	REQUIRE(pTarget != nullptr);
	POINT Point{ 8, 8 };
	::ClientToScreen(Window.DocumentPage().EditorHwnd(), &Point);
	const POINTL Screen{ Point.x, Point.y };

	DWORD nEffect = DROPEFFECT_COPY;
	REQUIRE(pTarget->DragEnter(pData, MK_LBUTTON, Screen, &nEffect) == S_OK);
	nEffect = DROPEFFECT_COPY;
	REQUIRE(pTarget->Drop(pData, MK_LBUTTON, Screen, &nEffect) == S_OK);

	const auto Cards = imported_cards(Fixture.App().Repositories(), Seeds[0].sDocumentId);
	REQUIRE(Cards.size() == 1);
	CHECK(Cards[0].sBody == u8"끌어 놓은 카드"_s);
	CHECK(Published == std::vector<std::string>{ Seeds[0].sDocumentId });
	REQUIRE(Fixture.Messages.size() == 1);
	CHECK(Fixture.Messages[0].hParent == Window.m_hWnd);
	CHECK(Fixture.Messages[0].sTitle == L"파일 드롭 실패");
	CHECK(Fixture.Messages[0].sText == L"판독 실패:\n- blank.txt: 가져올 비어 있지 않은 문단이 없습니다.");
	CHECK(Fixture.Messages[0].nIcon == MB_ICONERROR);
}

// 대응 원본: 없음. 원본은 Qt 의 ApplicationModal 이 하는 일이라 시험이 없다. pytest node ID 는 존재하지 않는다.
TEST_CASE("W7 a window opened while the import dialog is up stays disabled until the dialog closes", "[W7-import]")
{
	C_APP_FIXTURE Fixture;
	start_windows(Fixture, 1);
	HWND hOpened = nullptr;

	import_from_menu(Fixture.Window(0), [&](HWND)
	{
		CHECK(Fixture.App().CreateMainWindow());
		if (Fixture.WindowCount() != 2) { return; }
		hOpened = Fixture.Window(1).m_hWnd;
		CHECK_FALSE(::IsWindowEnabled(hOpened));
	});

	REQUIRE(hOpened != nullptr);
	CHECK(::IsWindowEnabled(hOpened));
}

// ---- 가져오기 대장 행(완료 라우팅·요청 창 수명·실패 상자) ----

namespace
{
	void subscribe_published(C_APP_FIXTURE& _Fixture, std::vector<std::string>& _Published)
	{
		_Fixture.App().ChangeBus().Subscribe(
			[&_Published](const std::string& _sId) { _Published.push_back(_sId); });
	}

	std::optional<std::string> current_card(C_MAIN& _Window)
	{
		return(_Window.DocumentPage().CardList().Projection()->CurrentCardId());
	}

	bool has_row(C_MAIN& _Window, const std::string& _sCardId)
	{
		return(_Window.DocumentPage().CardList().Projection()->RowForCard(_sCardId).has_value());
	}

	bool row_visible(C_MAIN& _Window, const std::string& _sCardId)
	{
		C_CARD_LIST& List = _Window.DocumentPage().CardList();
		const auto nRow = List.Projection()->RowForCard(_sCardId);
		return(nRow && List.RowRectDip(*nRow).nTop < List.ViewportHeightDip()
			&& List.RowRectDip(*nRow).Bottom() > 0);
	}

	// 확정된 가져오기 카드 하나의 ID 다.
	std::string imported_id(C_APP_FIXTURE& _Fixture, const std::string& _sDocumentId)
	{
		const auto Cards = imported_cards(_Fixture.App().Repositories(), _sDocumentId);
		REQUIRE(Cards.size() == 1);
		return(Cards[0].sId);
	}

	// 원본 _import_setup - 목록이 뷰포트를 넘게 채우고 중간 카드를 연결해 스크롤이 0 이 아니다.
	void open_middle_card(C_MAIN& _Window, const S_SEED& _Seed)
	{
		_Window.DocumentPage().SetSortMode(domain::E_CARD_LIST_SORT_MODE::Capture);
		REQUIRE(_Window.OpenCard(_Seed.CardIds[12]));
		REQUIRE(_Window.DocumentPage().CardList().ScrollOffsetDip() > 0);
	}

	// 창 없이 카드를 가진 문서다.
	S_SEED create_spare_document(C_APP_FIXTURE& _Fixture, std::size_t _nCards)
	{
		S_SEED Seed{ _Fixture.CreateDocument(u8"옮겨 갈 문서"_s, 1), {} };
		for (std::size_t n = 0; n < _nCards; ++n)
		{
			Seed.CardIds.push_back(_Fixture.CreateCard(Seed.sDocumentId, u8"다른 문서 카드 "_s + std::to_string(n)));
		}
		return(Seed);
	}

	enum class E_FAILURE { FilePreparation, DocumentId, DatabaseCommit };
	enum class E_REQUESTER { Live, DeadPending, DeadDone };

	// 원본 test_import_failure_routes_modal_only_to_live_request_window.
	void check_failure_route(E_FAILURE _eOrigin, E_REQUESTER _eRequester)
	{
		C_APP_FIXTURE Fixture;
		const auto Seeds = start_windows(Fixture, 2);
		C_DEBUG_OUTPUT_CAPTURE Output;
		const HWND hRequester = Fixture.Window(0).m_hWnd;
		const std::string sWindowId = Fixture.Window(0).WorkspaceId();
		std::vector<std::string> Failed;
		auto* pController = Fixture.App().ImportController();
		pController->SetFailedSink([&](const std::string& _sMessage) { Failed.push_back(_sMessage); });
		if (_eOrigin == E_FAILURE::DatabaseCommit)
		{
			Fixture.Execute("CREATE TRIGGER deny_import BEFORE INSERT ON cards "
				"BEGIN SELECT RAISE(ABORT, 'deny-import'); END");
		}
		const auto Path = _eOrigin == E_FAILURE::FilePreparation
			? Fixture.Root() / L"missing.txt" : write_file(Fixture, L"fail.txt", u8"확정까지 갈 가져오기"_s);
		const auto CloseRequester = [&]()
		{
			if (_eRequester == E_REQUESTER::Live) { return; }
			send_message(hRequester, WM_CLOSE, 0, 0);
			if (_eRequester == E_REQUESTER::DeadDone) { retire_closed_windows(); }
		};

		if (_eOrigin == E_FAILURE::DocumentId)
		{
			CloseRequester();
			pController->StartImport(sWindowId, std::nullopt, "unused.txt");
			CHECK(pController->PendingCount() == 0);
		}
		else
		{
			const std::u8string sPath = Path.u8string();
			pController->StartImport(sWindowId, Seeds[0].sDocumentId,
				std::string(reinterpret_cast<const char*>(sPath.data()), sPath.size()));
			// 결과가 창 은퇴보다 먼저 큐에 있어야 "은퇴 전" 상태가 고정된다.
			REQUIRE(wait_queued());
			CloseRequester();
		}
		REQUIRE(deliver(Fixture));

		REQUIRE(Failed.size() == 1);
		CHECK(imported_cards(Fixture.App().Repositories(), Seeds[0].sDocumentId).empty());
		const bool bLogged = Output.Contains(L"닫힌 요청 창의 가져오기 실패를 기록합니다: window=window-0");
		if (_eRequester != E_REQUESTER::Live)
		{
			CHECK(Fixture.Messages.empty());
			CHECK(bLogged);
			return;
		}
		CHECK_FALSE(bLogged);
		REQUIRE(Fixture.Messages.size() == 1);
		CHECK(Fixture.Messages[0].hParent == hRequester);
		CHECK(Fixture.Messages[0].sTitle == L"가져오기 실패");
		CHECK(Fixture.Messages[0].nIcon == MB_ICONERROR);
		if (_eOrigin == E_FAILURE::DocumentId) { CHECK(Fixture.Messages[0].sText == L"가져올 활성 문서가 없습니다."); }
		if (_eOrigin == E_FAILURE::DatabaseCommit)
		{
			CHECK(Fixture.Messages[0].sText.find(L"deny-import") != std::wstring::npos);
		}
	}

	// 원본의 두 "요청 창이 옮겨 가고 다른 창이 대상 문서를 연 뒤 완료" 시험의 공통 몸통이다.
	void check_completion_after_requester_moved()
	{
		C_APP_FIXTURE Fixture;
		std::vector<std::string> Published;
		const auto Seeds = start_windows(Fixture, 2);
		const S_SEED Other = create_spare_document(Fixture, 3);
		C_MAIN& Source = Fixture.Window(0);
		C_MAIN& Receiver = Fixture.Window(1);
		subscribe_published(Fixture, Published);
		start_import(Fixture, Source, write_file(Fixture, L"moved.txt", u8"원래 문서에 들어갈 카드"_s));
		REQUIRE(wait_queued());
		REQUIRE(Fixture.App().OpenDocument(Source.Token(), Other.sDocumentId));
		REQUIRE(Fixture.App().OpenDocument(Receiver.Token(), Seeds[0].sDocumentId));
		REQUIRE(Source.DocumentId() == Other.sDocumentId);
		REQUIRE(Receiver.DocumentId() == Seeds[0].sDocumentId);
		REQUIRE(Source.OpenCard(Other.CardIds[0]));
		REQUIRE(Receiver.OpenCard(Seeds[0].CardIds[0]));
		const std::wstring sSourceStatus = C_APP_FIXTURE::StatusText(Source);
		const std::wstring sSourceBody = Source.DocumentPage().Editor().PlainText();
		const std::wstring sReceiverBody = Receiver.DocumentPage().Editor().PlainText();

		REQUIRE(deliver(Fixture));

		const std::string sImported = imported_id(Fixture, Seeds[0].sDocumentId);
		CHECK(Published == std::vector<std::string>{ Seeds[0].sDocumentId });
		CHECK(has_row(Receiver, sImported));
		CHECK_FALSE(current_card(Receiver));
		CHECK(Receiver.DocumentPage().Editor().PlainText() == sReceiverBody);
		CHECK_FALSE(Receiver.DocumentPage().IsHistoryVisible());
		CHECK(C_APP_FIXTURE::StatusText(Receiver).find(L"2개 카드") == 0);
		CHECK_FALSE(has_row(Source, sImported));
		CHECK(current_card(Source) == std::optional<std::string>(Other.CardIds[0]));
		CHECK(Source.DocumentPage().Editor().PlainText() == sSourceBody);
		CHECK(C_APP_FIXTURE::StatusText(Source) == sSourceStatus);
	}

	// 원본 test_import_completion_for_ineligible_document_creates_card_without_reopening.
	void check_ineligible_target(const char* _pszColumn)
	{
		C_APP_FIXTURE Fixture;
		std::vector<std::string> Published;
		const auto Seeds = start_windows(Fixture, 1);
		const S_SEED Fallback = create_spare_document(Fixture, 1);
		C_MAIN& Window = Fixture.Window(0);
		start_import(Fixture, Window, write_file(Fixture, L"ineligible.txt", u8"상태 변경 전에 시작한 가져오기"_s));
		REQUIRE(wait_queued());
		Fixture.Execute(std::string("UPDATE documents SET ") + _pszColumn + " = 1 WHERE id = '"
			+ Seeds[0].sDocumentId + "'");
		REQUIRE(Fixture.App().PublishDocumentChange(Seeds[0].sDocumentId));
		REQUIRE(Window.DocumentId() == Fallback.sDocumentId);
		subscribe_published(Fixture, Published);

		REQUIRE(deliver(Fixture));

		CHECK(imported_cards(Fixture.App().Repositories(), Seeds[0].sDocumentId).size() == 1);
		CHECK(Published == std::vector<std::string>{ Seeds[0].sDocumentId });
		CHECK(Window.DocumentId() == Fallback.sDocumentId);
		CHECK(Fixture.Messages.empty());
	}

	// 요청 창이 아닌 창의 상태를 건드리지 않는지 보는 시험(닫힌 요청 창, 대상 문서 소유 창 없음)이다.
	void check_completion_without_owner()
	{
		C_APP_FIXTURE Fixture;
		std::vector<std::string> Published;
		const auto Seeds = start_windows(Fixture, 2);
		C_DEBUG_OUTPUT_CAPTURE Output;
		C_MAIN& Survivor = Fixture.Window(1);
		REQUIRE(Survivor.OpenCard(Seeds[1].CardIds[0]));
		std::size_t nImported = 0;
		Fixture.App().ImportController()->SetImportedSink(
			[&](const std::vector<domain::S_CARD>& _Cards) { nImported += _Cards.size(); });
		subscribe_published(Fixture, Published);
		start_import(Fixture, Fixture.Window(0), write_file(Fixture, L"ownerless.txt", u8"소유 창 없이 완료될 카드"_s));
		REQUIRE(wait_queued());
		send_message(Fixture.Window(0).m_hWnd, WM_CLOSE, 0, 0);
		retire_closed_windows();
		REQUIRE(Fixture.WindowCount() == 1);
		const std::wstring sStatus = C_APP_FIXTURE::StatusText(Survivor);
		const std::wstring sBody = Survivor.DocumentPage().Editor().PlainText();

		REQUIRE(deliver(Fixture));

		const std::string sImported = imported_id(Fixture, Seeds[0].sDocumentId);
		CHECK(nImported == 1);
		CHECK(Published == std::vector<std::string>{ Seeds[0].sDocumentId });
		CHECK_FALSE(Output.Contains(DISCARD_LOG));
		CHECK(Fixture.Messages.empty());
		CHECK(Survivor.DocumentId() == Seeds[1].sDocumentId);
		CHECK_FALSE(has_row(Survivor, sImported));
		CHECK(current_card(Survivor) == std::optional<std::string>(Seeds[1].CardIds[0]));
		CHECK(Survivor.DocumentPage().Editor().PlainText() == sBody);
		CHECK(C_APP_FIXTURE::StatusText(Survivor) == sStatus);
	}

	// 다른 스레드의 파일 열기를 핸들이 닫힐 때까지 붙드는 배치 oplock 이다.
	struct S_OPEN_HOLD
	{
		HANDLE hFile{ INVALID_HANDLE_VALUE };
		HANDLE hBreak{ ::CreateEventW(nullptr, TRUE, FALSE, nullptr) };
		OVERLAPPED Overlapped{};

		bool Hold(const std::filesystem::path& _Path)
		{
			hFile = ::CreateFileW(_Path.c_str(), GENERIC_READ,
				FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
				FILE_FLAG_OVERLAPPED, nullptr);
			Overlapped.hEvent = hBreak;
			return(hFile != INVALID_HANDLE_VALUE
				&& !::DeviceIoControl(hFile, FSCTL_REQUEST_BATCH_OPLOCK, nullptr, 0, nullptr, 0, nullptr, &Overlapped)
				&& ::GetLastError() == ERROR_IO_PENDING);
		}
		void Release()
		{
			if (hFile != INVALID_HANDLE_VALUE) { ::CloseHandle(hFile); }
			hFile = INVALID_HANDLE_VALUE;
		}
		~S_OPEN_HOLD()
		{
			this->Release();
			::CloseHandle(hBreak);
		}
	};
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_import_action_and_dialog_are_owned_by_request_window
TEST_CASE("PLAN-W7-0032 the import command and dialog belong to the window that asked", "[W7-import][PLAN-W7-0032]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 2);
	Fixture.sPickedImportFile = write_file(Fixture, L"owned.txt", u8"승인된 가져오기"_s).wstring();
	const auto Import = [&](C_MAIN& _Window)
	{
		import_from_menu(_Window, [&](HWND _hDialog)
		{
			CHECK(::GetWindow(_hDialog, GW_OWNER) == _Window.m_hWnd);
			press_button(_hDialog, ID_IMPORT_BROWSE);
			press_button(_hDialog, IDOK);
		});
		REQUIRE(deliver(Fixture));
	};

	Import(Fixture.Window(0));
	CHECK(imported_cards(Fixture.App().Repositories(), Seeds[0].sDocumentId).size() == 1);
	CHECK(imported_cards(Fixture.App().Repositories(), Seeds[1].sDocumentId).empty());

	send_message(Fixture.Window(0).m_hWnd, WM_CLOSE, 0, 0);
	retire_closed_windows();
	REQUIRE(Fixture.WindowCount() == 1);
	Import(Fixture.Window(0));

	CHECK(imported_cards(Fixture.App().Repositories(), Seeds[1].sDocumentId).size() == 1);
	CHECK(Fixture.PickOwners.size() == 2);
	CHECK(Fixture.Messages.empty());
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_menu_import_reveals_created_card_without_changing_edit_session
TEST_CASE("PLAN-W7-0034 a completed import is revealed while the dirty edit session and focus stay", "[W7-import][PLAN-W7-0034]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 1, 30);
	C_MAIN& Window = Fixture.Window(0);
	C_DOCUMENT_PAGE& Page = Window.DocumentPage();
	open_middle_card(Window, Seeds[0]);
	Fixture.Type(Window, L" 편집 중");
	::SetFocus(Page.EditorHwnd());
	REQUIRE(Page.HasDirtySession());
	const std::wstring sBefore = Page.Editor().PlainText();

	start_import(Fixture, Window, write_file(Fixture, L"reveal.txt", u8"가져온 카드"_s));
	REQUIRE(deliver(Fixture));

	const std::string sImported = imported_id(Fixture, Seeds[0].sDocumentId);
	CHECK(current_card(Window) == std::optional<std::string>(sImported));
	CHECK(row_visible(Window, sImported));
	CHECK(Page.HasDirtySession());
	CHECK(Page.Editor().PlainText() == sBefore);
	CHECK(::GetFocus() == Page.EditorHwnd());
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_menu_import_into_other_document_is_not_tracked
TEST_CASE("PLAN-W7-0036 an import for a document the window left does not move the active page", "[W7-import][PLAN-W7-0036]")
{
	C_APP_FIXTURE Fixture;
	std::vector<std::string> Published;
	const auto Seeds = start_windows(Fixture, 1);
	const S_SEED Other = create_spare_document(Fixture, 30);
	C_MAIN& Window = Fixture.Window(0);
	C_DOCUMENT_PAGE& Page = Window.DocumentPage();
	subscribe_published(Fixture, Published);
	start_import(Fixture, Window, write_file(Fixture, L"late.txt", u8"떠난 뒤에 도착한 카드"_s));
	REQUIRE(wait_queued());
	REQUIRE(Fixture.App().OpenDocument(Window.Token(), Other.sDocumentId));
	open_middle_card(Window, Other);
	const int nScroll = Page.CardList().ScrollOffsetDip();
	const std::wstring sStatus = C_APP_FIXTURE::StatusText(Window);
	const std::wstring sBody = Page.Editor().PlainText();

	REQUIRE(deliver(Fixture));

	const std::string sImported = imported_id(Fixture, Seeds[0].sDocumentId);
	CHECK(Published == std::vector<std::string>{ Seeds[0].sDocumentId });
	CHECK_FALSE(has_row(Window, sImported));
	CHECK(current_card(Window) == std::optional<std::string>(Other.CardIds[12]));
	CHECK(Page.CardList().ScrollOffsetDip() == nScroll);
	CHECK(Page.Editor().PlainText() == sBody);
	CHECK(C_APP_FIXTURE::StatusText(Window) == sStatus);
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_menu_import_without_active_page_publishes_payload_document
TEST_CASE("PLAN-W7-0045 a completion into a window without a page still publishes the document", "[W7-import][PLAN-W7-0045]")
{
	C_APP_FIXTURE Fixture;
	std::vector<std::string> Published;
	const auto Seeds = start_windows(Fixture, 1);
	const S_SEED Target = create_spare_document(Fixture, 0);
	C_MAIN& Window = Fixture.Window(0);
	// 고를 문서가 없고 새 문서도 만들 수 없으면 창은 문서 없이 남는다.
	Fixture.Execute("UPDATE documents SET archived_at_us = 1 WHERE id = '" + Target.sDocumentId + "'");
	Fixture.Execute("CREATE TRIGGER deny_document BEFORE INSERT ON documents "
		"BEGIN SELECT RAISE(ABORT, 'deny'); END");
	Fixture.Execute("UPDATE documents SET trashed_at_us = 1 WHERE id = '" + Seeds[0].sDocumentId + "'");
	REQUIRE(Fixture.App().PublishDocumentChange(Seeds[0].sDocumentId));
	REQUIRE_FALSE(Window.DocumentId());
	const std::wstring sStatus = C_APP_FIXTURE::StatusText(Window);
	CHECK(sStatus == L"문서를 선택하거나 새 문서를 만드세요.");
	subscribe_published(Fixture, Published);
	Fixture.Messages.clear();
	const std::u8string sPath = write_file(Fixture, L"nopage.txt", u8"무페이지 완료 카드"_s).u8string();

	Fixture.App().ImportController()->StartImport(Window.WorkspaceId(), Target.sDocumentId,
		std::string(reinterpret_cast<const char*>(sPath.data()), sPath.size()));
	REQUIRE(deliver(Fixture));

	CHECK(imported_cards(Fixture.App().Repositories(), Target.sDocumentId).size() == 1);
	CHECK(Published == std::vector<std::string>{ Target.sDocumentId });
	CHECK_FALSE(Window.DocumentId());
	CHECK(C_APP_FIXTURE::StatusText(Window) == sStatus);
	CHECK(Fixture.Messages.empty());
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_menu_import_from_history_view_returns_to_card_surface
TEST_CASE("PLAN-W7-0046 a completion while the history view is up returns to the card surface", "[W7-import][PLAN-W7-0046]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 1, 30);
	C_MAIN& Window = Fixture.Window(0);
	C_DOCUMENT_PAGE& Page = Window.DocumentPage();
	open_middle_card(Window, Seeds[0]);
	const std::wstring sBody = Page.Editor().PlainText();
	send_message(Window.m_hWnd, WM_COMMAND, IDM_HISTORY, 0);
	REQUIRE(Page.IsHistoryVisible());

	start_import(Fixture, Window, write_file(Fixture, L"history.txt", u8"이력 화면에서 가져온 카드"_s));
	REQUIRE(deliver(Fixture));

	const std::string sImported = imported_id(Fixture, Seeds[0].sDocumentId);
	CHECK_FALSE(Page.IsHistoryVisible());
	CHECK(current_card(Window) == std::optional<std::string>(sImported));
	CHECK(row_visible(Window, sImported));
	CHECK(Page.Editor().PlainText() == sBody);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_async_import_routes_payload_document_to_new_owner_without_tracking
TEST_CASE("PLAN-W7-0053 an async import reaches the new owner of the document without tracking it", "[W7-import][PLAN-W7-0053]")
{
	check_completion_after_requester_moved();
}

// 대응 원본: tests/ui/test_multiwindow.py::test_pending_import_without_document_owner_finishes_without_ui_error
TEST_CASE("PLAN-W7-0055 an import whose document has no owner window finishes without any box", "[W7-import][PLAN-W7-0055]")
{
	check_completion_without_owner();
}

// 대응 원본: tests/ui/test_multiwindow.py::test_import_failure_routes_modal_only_to_live_request_window[file_preparation-dead_deferred_pending]
TEST_CASE("PLAN-W7-0057 a read failure for a closed unretired request window is only logged", "[W7-import][PLAN-W7-0057][WTL-CAP-PL-016]")
{
	check_failure_route(E_FAILURE::FilePreparation, E_REQUESTER::DeadPending);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_import_failure_routes_modal_only_to_live_request_window[file_preparation-dead_deferred_done]
TEST_CASE("PLAN-W7-0058 a read failure for a retired request window is only logged", "[W7-import][PLAN-W7-0058]")
{
	check_failure_route(E_FAILURE::FilePreparation, E_REQUESTER::DeadDone);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_import_failure_routes_modal_only_to_live_request_window[document_id_validation-live]
TEST_CASE("PLAN-W7-0059 a missing document id shows one box on the live request window", "[W7-import][PLAN-W7-0059]")
{
	check_failure_route(E_FAILURE::DocumentId, E_REQUESTER::Live);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_import_failure_routes_modal_only_to_live_request_window[document_id_validation-dead_deferred_pending]
TEST_CASE("PLAN-W7-0060 a missing document id for a closed unretired window is only logged", "[W7-import][PLAN-W7-0060]")
{
	check_failure_route(E_FAILURE::DocumentId, E_REQUESTER::DeadPending);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_import_failure_routes_modal_only_to_live_request_window[document_id_validation-dead_deferred_done]
TEST_CASE("PLAN-W7-0061 a missing document id for a retired window is only logged", "[W7-import][PLAN-W7-0061]")
{
	check_failure_route(E_FAILURE::DocumentId, E_REQUESTER::DeadDone);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_import_failure_routes_modal_only_to_live_request_window[database_commit-live]
TEST_CASE("PLAN-W7-0062 a commit failure shows one box on the live request window", "[W7-import][PLAN-W7-0062]")
{
	check_failure_route(E_FAILURE::DatabaseCommit, E_REQUESTER::Live);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_import_failure_routes_modal_only_to_live_request_window[database_commit-dead_deferred_pending]
TEST_CASE("PLAN-W7-0063 a commit failure for a closed unretired window is only logged", "[W7-import][PLAN-W7-0063]")
{
	check_failure_route(E_FAILURE::DatabaseCommit, E_REQUESTER::DeadPending);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_import_failure_routes_modal_only_to_live_request_window[database_commit-dead_deferred_done]
TEST_CASE("PLAN-W7-0064 a commit failure for a retired window is only logged", "[W7-import][PLAN-W7-0064]")
{
	check_failure_route(E_FAILURE::DatabaseCommit, E_REQUESTER::DeadDone);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_start_import_after_shutdown_is_ignored_without_worker_or_signals
TEST_CASE("PLAN-W7-0066 an import requested after shutdown began starts no worker and tells nobody", "[W7-import][PLAN-W7-0066]")
{
	C_APP_FIXTURE Fixture;
	const auto Seeds = start_windows(Fixture, 1);
	C_DEBUG_OUTPUT_CAPTURE Output;
	int nSignals = 0;
	auto* pController = Fixture.App().ImportController();
	pController->SetImportedSink([&](const std::vector<domain::S_CARD>&) { ++nSignals; });
	pController->SetFailedSink([&](const std::string&) { ++nSignals; });
	pController->BeginShutdown();

	start_import(Fixture, Fixture.Window(0), write_file(Fixture, L"after.txt", u8"시작되면 안 되는 가져오기"_s));
	CHECK(pController->PendingCount() == 0);
	C_APP_FIXTURE::Pump();

	CHECK(nSignals == 0);
	CHECK(Fixture.Messages.empty());
	CHECK(Output.Contains(L"종료 중인 가져오기 요청을 시작하지 않습니다: window=window-0"));
	CHECK(imported_after_stop(Fixture, Seeds[0].sDocumentId) == 0);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_live_request_window_publishes_original_document_without_tracking_it
TEST_CASE("PLAN-W7-0067 a live request window that moved away is left alone by the completion", "[W7-import][PLAN-W7-0067]")
{
	check_completion_after_requester_moved();
}

// 대응 원본: tests/ui/test_multiwindow.py::test_reverse_order_import_completions_keep_requester_and_document_correlation
TEST_CASE("PLAN-W7-0068 completions arriving in reverse order stay with their own window and document", "[W7-import][PLAN-W7-0068][WTL-CAP-NC-029]")
{
	C_APP_FIXTURE Fixture;
	std::vector<std::string> Published;
	std::vector<std::string> Completed;
	const auto Seeds = start_windows(Fixture, 2);
	// 픽스처보다 먼저 파괴돼야 실패 경로에서도 종료가 작업 스레드를 기다리며 멈추지 않는다.
	S_OPEN_HOLD Hold;
	auto* pController = Fixture.App().ImportController();
	pController->SetImportedSink([&](const std::vector<domain::S_CARD>& _Cards)
	{
		Completed.push_back(_Cards.back().sDocumentId);
	});
	subscribe_published(Fixture, Published);
	const auto First = write_file(Fixture, L"reverse-first.txt", u8"첫 요청에서 만든 카드"_s);
	const auto Second = write_file(Fixture, L"reverse-second.txt", u8"둘째 요청에서 만든 카드"_s);
	REQUIRE(Hold.Hold(First));

	start_import(Fixture, Fixture.Window(0), First);
	start_import(Fixture, Fixture.Window(1), Second);
	REQUIRE(wait_until([pController]() { return(pController->PendingCount() == 1); }, std::chrono::seconds(5)));
	Hold.Release();
	REQUIRE(deliver(Fixture));

	const std::vector<std::string> Expected{ Seeds[1].sDocumentId, Seeds[0].sDocumentId };
	CHECK(Completed == Expected);
	CHECK(Published == Expected);
	CHECK(current_card(Fixture.Window(0))
		== std::optional<std::string>(imported_id(Fixture, Seeds[0].sDocumentId)));
	CHECK(current_card(Fixture.Window(1))
		== std::optional<std::string>(imported_id(Fixture, Seeds[1].sDocumentId)));
	CHECK(Fixture.Messages.empty());
}

// 대응 원본: tests/ui/test_multiwindow.py::test_last_window_close_discards_pending_import_but_non_last_close_preserves_it[non-last-window]
TEST_CASE("PLAN-W7-0069 closing a window that is not the last keeps the pending import", "[W7-import][PLAN-W7-0069]")
{
	check_completion_without_owner();
}

// 대응 원본: tests/ui/test_multiwindow.py::test_import_bus_disruption_keeps_publish_and_skips_stale_reveal[close]
TEST_CASE("PLAN-W7-0071 a request window closed during the publish gets no reveal", "[W7-import][PLAN-W7-0071][WTL-CAP-PL-015]")
{
	C_APP_FIXTURE Fixture;
	std::vector<std::string> Published;
	const auto Seeds = start_windows(Fixture, 2);
	const HWND hRequester = Fixture.Window(0).m_hWnd;
	subscribe_published(Fixture, Published);
	Fixture.App().ChangeBus().Subscribe([&](const std::string& _sId)
	{
		if (_sId == Seeds[0].sDocumentId) { ::SendMessageW(hRequester, WM_CLOSE, 0, 0); }
	});

	start_import(Fixture, Fixture.Window(0), write_file(Fixture, L"close.txt", u8"발행 중 닫히는 창"_s));
	REQUIRE(deliver(Fixture));

	CHECK(Published == std::vector<std::string>{ Seeds[0].sDocumentId });
	CHECK(imported_cards(Fixture.App().Repositories(), Seeds[0].sDocumentId).size() == 1);
	CHECK(Fixture.WindowCount() == 1);
	CHECK(Fixture.Messages.empty());
}

// 대응 원본: tests/ui/test_multiwindow.py::test_import_bus_disruption_keeps_publish_and_skips_stale_reveal[switch-document]
TEST_CASE("PLAN-W7-0072 a document switch during the publish leaves the new document untouched", "[W7-import][PLAN-W7-0072]")
{
	C_APP_FIXTURE Fixture;
	std::vector<std::string> Published;
	const auto Seeds = start_windows(Fixture, 1, 30);
	const S_SEED Other = create_spare_document(Fixture, 30);
	C_MAIN& Window = Fixture.Window(0);
	Window.DocumentPage().SetSortMode(domain::E_CARD_LIST_SORT_MODE::Capture);
	REQUIRE(Window.DocumentPage().RevealCard(Seeds[0].CardIds[20]));
	REQUIRE(Window.DocumentPage().CardList().ScrollOffsetDip() > 0);
	subscribe_published(Fixture, Published);
	Fixture.App().ChangeBus().Subscribe([&](const std::string& _sId)
	{
		if (_sId == Seeds[0].sDocumentId) { Fixture.App().OpenDocument(Window.Token(), Other.sDocumentId); }
	});

	start_import(Fixture, Window, write_file(Fixture, L"switch.txt", u8"발행 중 문서 전환"_s));
	REQUIRE(deliver(Fixture));

	CHECK(Published == std::vector<std::string>{ Seeds[0].sDocumentId });
	CHECK(imported_cards(Fixture.App().Repositories(), Seeds[0].sDocumentId).size() == 1);
	REQUIRE(Window.DocumentId() == Other.sDocumentId);
	CHECK_FALSE(current_card(Window));
	CHECK(Window.DocumentPage().CardList().ScrollOffsetDip() == 0);
}

// 대응 원본: tests/ui/test_multiwindow.py::test_document_change_consumer_exception_is_logged_and_does_not_block_reveal
TEST_CASE("PLAN-W7-0074 a throwing change consumer is logged and does not block the reveal", "[W7-import][PLAN-W7-0074][WTL-CAP-NC-030]")
{
	C_APP_FIXTURE Fixture;
	std::vector<std::string> Published;
	const auto Seeds = start_windows(Fixture, 1);
	C_DEBUG_OUTPUT_CAPTURE Output;
	Fixture.App().ChangeBus().Subscribe([](const std::string&) { throw std::runtime_error("consumer"); });
	subscribe_published(Fixture, Published);

	start_import(Fixture, Fixture.Window(0), write_file(Fixture, L"consumer.txt", u8"공개될 카드"_s));
	REQUIRE(deliver(Fixture));

	CHECK(Published == std::vector<std::string>{ Seeds[0].sDocumentId });
	CHECK(Output.Contains(L"문서 변경 구독자가 실패했습니다"));
	CHECK(current_card(Fixture.Window(0))
		== std::optional<std::string>(imported_id(Fixture, Seeds[0].sDocumentId)));
}

// 대응 원본: tests/ui/test_multiwindow.py::test_active_import_echo_guard_suppresses_self_echo_and_recovers
TEST_CASE("PLAN-W7-0076 an import publishes once and the next publish refreshes the page again", "[W7-import][PLAN-W7-0076]")
{
	C_APP_FIXTURE Fixture;
	std::vector<std::string> Published;
	const auto Seeds = start_windows(Fixture, 1);
	C_MAIN& Window = Fixture.Window(0);
	subscribe_published(Fixture, Published);

	start_import(Fixture, Window, write_file(Fixture, L"echo.txt", u8"에코 가드 가져오기"_s));
	REQUIRE(deliver(Fixture));
	CHECK(Published == std::vector<std::string>{ Seeds[0].sDocumentId });
	CHECK(current_card(Window) == std::optional<std::string>(imported_id(Fixture, Seeds[0].sDocumentId)));

	const std::string sLater = Fixture.CreateCard(Seeds[0].sDocumentId, u8"뒤에 만든 카드"_s);
	REQUIRE(Fixture.App().PublishDocumentChange(Seeds[0].sDocumentId));
	CHECK(has_row(Window, sLater));
	CHECK_FALSE(current_card(Window));
}

// 대응 원본: tests/ui/test_multiwindow.py::test_import_completion_for_ineligible_document_creates_card_without_reopening[archive]
TEST_CASE("PLAN-W7-0077 a completion for an archived document adds the card without reopening it", "[W7-import][PLAN-W7-0077]")
{
	check_ineligible_target("archived_at_us");
}

// 대응 원본: tests/ui/test_multiwindow.py::test_import_completion_for_ineligible_document_creates_card_without_reopening[trash]
TEST_CASE("PLAN-W7-0078 a completion for a trashed document adds the card without reopening it", "[W7-import][PLAN-W7-0078]")
{
	check_ineligible_target("trashed_at_us");
}

// 대응 원본: tests/ui/test_multiwindow.py::test_import_completion_after_purge_fails_without_payload_or_bus_publish
TEST_CASE("PLAN-W7-0079 a completion after the document was purged fails without a publish", "[W7-import][PLAN-W7-0079]")
{
	C_APP_FIXTURE Fixture;
	std::vector<std::string> Published;
	const auto Seeds = start_windows(Fixture, 1);
	int nImported = 0;
	int nFailed = 0;
	auto* pController = Fixture.App().ImportController();
	pController->SetImportedSink([&](const std::vector<domain::S_CARD>&) { ++nImported; });
	pController->SetFailedSink([&](const std::string&) { ++nFailed; });
	subscribe_published(Fixture, Published);
	start_import(Fixture, Fixture.Window(0), write_file(Fixture, L"purged.txt", u8"purge 뒤 실패할 본문"_s));
	REQUIRE(wait_queued());
	Fixture.Execute("UPDATE documents SET trashed_at_us = 1 WHERE id = '" + Seeds[0].sDocumentId + "'");
	Fixture.PurgeDocument(Seeds[0].sDocumentId);

	REQUIRE(deliver(Fixture));

	CHECK(nFailed == 1);
	CHECK(nImported == 0);
	CHECK(Published.empty());
	domain::S_DOCUMENT Document;
	CHECK(Fixture.App().Repositories().GetDocument(Seeds[0].sDocumentId, &Document)
		== storage::E_REPO_RESULT::NotFound);
	CHECK(imported_cards(Fixture.App().Repositories(), Seeds[0].sDocumentId).empty());
}
