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
