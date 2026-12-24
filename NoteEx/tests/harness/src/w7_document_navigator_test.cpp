#include <catch_amalgamated.hpp>

#include "pynote/harness/win32_harness.h"

// windows.h 의 CreateEvent 매크로는 repositories.h 의 멤버 이름을 바꾼다 - 다른 TU 와 같은
// 순서 계약이다.
#ifdef CreateEvent
#undef CreateEvent
#endif

#include "CChangeBus.h"
#include "CDocumentListDialog.h"

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/purge_service.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/migration_runner.h"
#include "pynote/core/storage/repositories.h"

#include <D2DWrapp/D2DDevice.h>
#include <D2DWrapp/D2DText.h>

#include <sqlite3/sqlite3.h>

#include <commctrl.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#pragma comment(lib, "NoteExCore")
#pragma comment(lib, "D2DWrapp")

// 원본 시험(tests/ui/test_document_navigator.py)은 MainWindow 를 거친다. 여기서는 내비게이터와
// 문서 목록 창을 실제 HWND 로 띄우고 앱 결선 몫(창의 페이지 교체·보충)은 다루지 않는다.
namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace shell = pynote::shell;
	namespace storage = pynote::core::storage;

	using pynote::harness::send_message;
	using V = app::E_DOCUMENT_VIEW;

	constexpr std::int64_t BASE_CLOCK_US = 1'700'000'000'000'000LL; // 2023-11-14 22:13:20 UTC
	constexpr std::int64_t DAY_US = 86'400'000'000LL;

	std::string u8s(const char8_t* _pszText)
	{
		return(std::string(reinterpret_cast<const char*>(_pszText)));
	}

	struct S_INPUT_CALL
	{
		std::wstring sTitle;
		std::wstring sLabel;
		std::wstring sInitial;
	};

	struct S_CONFIRM_CALL
	{
		std::wstring sTitle;
		std::wstring sText;
	};

	struct S_MESSAGE_CALL
	{
		shell::E_DOCUMENT_MESSAGE eKind;
		std::wstring sTitle;
		std::wstring sText;
	};

	class C_FIXTURE
	{
	public:
		C_FIXTURE()
			: m_Directory(std::filesystem::temp_directory_path() /
				("noteex_navi_" + std::to_string(::GetCurrentProcessId()) + "_" + std::to_string(++s_nSequence)))
			, m_Repositories(m_Database)
			, m_Host(pynote::harness::TestWindowOptions{ L"W7 document navigator", 700, 800, false })
		{
			std::error_code Error;
			std::filesystem::remove_all(m_Directory, Error);
			std::filesystem::create_directories(m_Directory);
			const std::string sPath = (m_Directory / "pynote-test.sqlite3").string();
			REQUIRE(m_Database.Open(sPath));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, sPath);
			REQUIRE(Runner.Run(m_Database) == storage::E_MIGRATE_RESULT::Ok);
			m_Service = std::make_unique<app::C_DOCUMENT_SERVICE>(m_Database, m_Repositories,
				[this]() { return(this->tick_()); }, [this]() { return("doc-" + std::to_string(++m_nId)); });
			m_Cards = std::make_unique<app::C_CARD_SERVICE>(m_Database, m_Repositories, m_Parser,
				[this]() { return(this->tick_()); }, [this]() { return("data-" + std::to_string(++m_nId)); });
			REQUIRE(m_Device.Initialize());
			REQUIRE(m_Text.Initialize(&m_Device));
		}

		~C_FIXTURE()
		{
			m_Dialog.Destroy();
			m_Navigator.Destroy();
			m_Cards.reset();
			m_Service.reset();
			m_Database.Close();
			std::error_code Error;
			std::filesystem::remove_all(m_Directory, Error);
		}

		C_FIXTURE(const C_FIXTURE&) = delete;
		C_FIXTURE& operator=(const C_FIXTURE&) = delete;

		shell::S_DOCUMENT_PROMPTS Prompts()
		{
			shell::S_DOCUMENT_PROMPTS Result;
			Result.InputText = [this](HWND, const std::wstring& _sTitle, const std::wstring& _sLabel,
				const std::wstring& _sInitial) -> std::optional<std::wstring>
			{
				m_Inputs.push_back({ _sTitle, _sLabel, _sInitial });
				if (m_InputAnswers.empty()) { return(std::nullopt); }
				const std::optional<std::wstring> Answer = m_InputAnswers.front();
				m_InputAnswers.pop_front();
				return(Answer);
			};
			Result.ConfirmDefaultNo = [this](HWND, const std::wstring& _sTitle, const std::wstring& _sText)
			{
				m_Confirms.push_back({ _sTitle, _sText });
				if (m_ConfirmAnswers.empty()) { return(false); }
				const bool bAnswer = m_ConfirmAnswers.front();
				m_ConfirmAnswers.pop_front();
				return(bAnswer);
			};
			Result.Message = [this](HWND, shell::E_DOCUMENT_MESSAGE _eKind, const std::wstring& _sTitle,
				const std::wstring& _sText)
			{
				m_Messages.push_back({ _eKind, _sTitle, _sText });
			};
			return(Result);
		}

		shell::S_DOCUMENT_NAVIGATOR_CONTEXT Context()
		{
			shell::S_DOCUMENT_NAVIGATOR_CONTEXT Result;
			Result.pDatabase = &m_Database;
			Result.pRepositories = &m_Repositories;
			Result.pService = m_Service.get();
			Result.pDevice = &m_Device;
			Result.pText = &m_Text;
			Result.Prompts = this->Prompts();
			Result.DestructivePreflight = [this](const std::string&) { ++m_nPreflights; return(m_bPreflight); };
			Result.Log = [this](const std::wstring& _sText) { m_Logs.push_back(_sText); };
			Result.sTimeZone = L"UTC";
			return(Result);
		}

		C_DOCUMENT_NAVIGATOR& OpenNavigator()
		{
			shell::S_DOCUMENT_NAVIGATOR_EVENTS Events;
			Events.OpenRequested = [this](const std::string& _sId) { this->opened_(_sId, m_Navigator); };
			Events.Created = [this](const std::string& _sId) { m_Events.push_back("created:" + _sId); };
			Events.StateChanged = [this](const std::string& _sId) { m_Events.push_back("state:" + _sId); };
			Events.DocumentsChanged = [this]() { m_Events.push_back("changed"); };
			Events.PurgeRequested = [this](const std::string& _sId) { m_Events.push_back("purge:" + _sId); };
			REQUIRE(m_Navigator.Initialize(::GetModuleHandleW(nullptr), m_Host.hwnd(), this->Context(), Events));
			::MoveWindow(m_Navigator.Hwnd(), 0, 0, 320, 600, FALSE);
			return(m_Navigator);
		}

		C_DOCUMENT_LIST_DIALOG& OpenDialog()
		{
			shell::S_DOCUMENT_LIST_EVENTS Events;
			Events.DocumentOpenRequested = [this](const std::string& _sId)
			{ this->opened_(_sId, m_Dialog.Navigator()); };
			Events.DocumentCreated = [this](const std::string& _sId) { m_Events.push_back("created:" + _sId); };
			Events.OpenInNewWindowRequested = [this](const std::string& _sId)
			{ m_Events.push_back("window:" + _sId); };
			Events.DocumentPurgeRequested = [this](const std::string& _sId) { m_Events.push_back("purge:" + _sId); };
			Events.DocumentStateChanged = [this](const std::string& _sId) { m_Events.push_back("state:" + _sId); };
			REQUIRE(m_Dialog.Initialize(::GetModuleHandleW(nullptr), m_Host.hwnd(), this->Context(), Events));
			return(m_Dialog);
		}

		std::string Create(C_DOCUMENT_NAVIGATOR& _Navigator, const wchar_t* _pszTitle)
		{
			const shell::S_DOCUMENT_OUTCOME Outcome = _Navigator.CreateDocument(std::wstring(_pszTitle));
			REQUIRE(Outcome.bOk);
			return(Outcome.Document.sId);
		}

		// 창을 거치지 않고 저장소에 만든다.
		std::string Seed(const std::string& _sTitle)
		{
			domain::S_DOCUMENT Document;
			REQUIRE(m_Service->CreateDocument(_sTitle, &Document) == app::E_DOCUMENT_RESULT::Ok);
			return(Document.sId);
		}

		void AddCard(const std::string& _sDocumentId, const std::string& _sBody)
		{
			domain::S_CARD Card;
			REQUIRE(m_Cards->CreateCard(_sDocumentId, _sBody, domain::E_CAPTURE_OPERATION_SOURCE::Typing,
				std::nullopt, &Card) == app::E_CARD_SERVICE_RESULT::Ok);
		}

		domain::S_DOCUMENT Load(const std::string& _sId)
		{
			domain::S_DOCUMENT Document;
			REQUIRE(m_Repositories.GetDocument(_sId, &Document) == storage::E_REPO_RESULT::Ok);
			return(Document);
		}

		std::size_t DocumentCount()
		{
			std::vector<domain::S_DOCUMENT> Documents;
			REQUIRE(m_Repositories.ListDocuments(&Documents) == storage::E_REPO_RESULT::Ok);
			return(Documents.size());
		}

		void Execute(const char* _pszSql)
		{
			char* pszError = nullptr;
			const int nResult = ::sqlite3_exec(m_Database.Handle(), _pszSql, nullptr, nullptr, &pszError);
			if (pszError) { ::sqlite3_free(pszError); }
			REQUIRE(nResult == SQLITE_OK);
		}

		// 모든 표의 모든 행을 한 문자열로 뜬다.
		std::string Dump()
		{
			const auto append = [](void* _pOut, int _nColumns, char** _ppValues, char**) -> int
			{
				auto* pOut = static_cast<std::string*>(_pOut);
				for (int nColumn = 0; nColumn < _nColumns; ++nColumn)
				{
					*pOut += _ppValues[nColumn] ? _ppValues[nColumn] : "<null>";
					*pOut += '|';
				}
				*pOut += '\n';
				return(0);
			};
			std::vector<std::string> Tables;
			const auto collect = [](void* _pOut, int, char** _ppValues, char**) -> int
			{
				static_cast<std::vector<std::string>*>(_pOut)->push_back(_ppValues[0]);
				return(0);
			};
			REQUIRE(::sqlite3_exec(m_Database.Handle(),
				"SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY name", +collect, &Tables, nullptr) ==
				SQLITE_OK);
			REQUIRE(Tables.size() > 5);
			std::string sResult;
			for (const std::string& sTable : Tables)
			{
				sResult += "[" + sTable + "]\n";
				const std::string sSql = "SELECT * FROM \"" + sTable + "\"";
				REQUIRE(::sqlite3_exec(m_Database.Handle(), sSql.c_str(), +append, &sResult, nullptr) == SQLITE_OK);
			}
			return(sResult);
		}

		storage::C_DATABASE& Db() { return(m_Database); }
		storage::C_REPOSITORIES& Repo() { return(m_Repositories); }
		HWND Host() const { return(m_Host.hwnd()); }

		std::vector<std::string> m_Events;
		std::vector<S_INPUT_CALL> m_Inputs;
		std::vector<S_CONFIRM_CALL> m_Confirms;
		std::vector<S_MESSAGE_CALL> m_Messages;
		std::vector<std::wstring> m_Logs;
		std::deque<std::optional<std::wstring>> m_InputAnswers;
		std::deque<bool> m_ConfirmAnswers;
		std::int64_t m_nNow{ BASE_CLOCK_US };
		std::int64_t m_nStep{ 1'000'000 };
		bool m_bPreflight{ true };
		int m_nPreflights{ 0 };
		bool m_bHideOnOpen{ false };
		bool m_bRefreshOnOpen{ false };

	private:
		std::int64_t tick_()
		{
			const std::int64_t nResult = m_nNow;
			m_nNow += m_nStep;
			return(nResult);
		}

		void opened_(const std::string& _sId, C_DOCUMENT_NAVIGATOR& _Navigator)
		{
			m_Events.push_back("open:" + _sId);
			if (m_bRefreshOnOpen) { _Navigator.Refresh(); }
			if (m_bHideOnOpen) { m_Dialog.Hide(); }
		}

		static inline int s_nSequence = 0;
		std::filesystem::path m_Directory;
		storage::C_DATABASE m_Database;
		storage::C_REPOSITORIES m_Repositories;
		domain::C_PARAGRAPH_PARSER m_Parser;
		std::unique_ptr<app::C_DOCUMENT_SERVICE> m_Service;
		std::unique_ptr<app::C_CARD_SERVICE> m_Cards;
		d2d::C_D2D_DEVICE m_Device;
		d2d::C_D2D_TEXT m_Text;
		pynote::harness::TestWindow m_Host;
		int m_nId{ 0 };
		C_DOCUMENT_NAVIGATOR m_Navigator;
		C_DOCUMENT_LIST_DIALOG m_Dialog;
	};

	using Ids = std::vector<std::string>;

	bool contains(const Ids& _Ids, const std::string& _sId)
	{
		return(std::find(_Ids.begin(), _Ids.end(), _sId) != _Ids.end());
	}

	bool shown(HWND _hWnd) { return((::GetWindowLongPtrW(_hWnd, GWL_STYLE) & WS_VISIBLE) != 0); }

	std::wstring text_of(HWND _hWnd)
	{
		wchar_t szText[512]{};
		::GetWindowTextW(_hWnd, szText, 512);
		return(szText);
	}

	bool is_default(HWND _hButton)
	{
		return((::GetWindowLongPtrW(_hButton, GWL_STYLE) & BS_TYPEMASK) == BS_DEFPUSHBUTTON);
	}

	void select_row(C_DOCUMENT_NAVIGATOR& _Navigator, int _nRow)
	{
		send_message(_Navigator.ListHwnd(), LB_SETCURSEL, static_cast<WPARAM>(_nRow), 0);
		send_message(_Navigator.Hwnd(), WM_COMMAND, MAKEWPARAM(shell::IDC_NAVIGATOR_LIST, LBN_SELCHANGE),
			reinterpret_cast<LPARAM>(_Navigator.ListHwnd()));
	}

	void select_id(C_DOCUMENT_NAVIGATOR& _Navigator, const std::string& _sId)
	{
		const Ids Visible = _Navigator.VisibleDocumentIds();
		const auto found = std::find(Visible.begin(), Visible.end(), _sId);
		REQUIRE(found != Visible.end());
		select_row(_Navigator, static_cast<int>(found - Visible.begin()));
	}

	void press(C_DOCUMENT_NAVIGATOR& _Navigator, UINT _nId)
	{
		REQUIRE(_Navigator.InvokeButton(_Navigator.ControlHwnd(_nId)));
	}

	void notify_view(C_DOCUMENT_NAVIGATOR& _Navigator, UINT _nCode)
	{
		send_message(_Navigator.Hwnd(), WM_COMMAND, MAKEWPARAM(shell::IDC_NAVIGATOR_VIEW, _nCode),
			reinterpret_cast<LPARAM>(_Navigator.ViewHwnd()));
	}

	void key(HWND _hTarget, UINT _nKey) { send_message(_hTarget, WM_KEYDOWN, _nKey, 0); }

	LPARAM row_point(HWND _hList, int _nRow)
	{
		RECT Item{};
		REQUIRE(send_message(_hList, LB_GETITEMRECT, static_cast<WPARAM>(_nRow),
			reinterpret_cast<LPARAM>(&Item)) != LB_ERR);
		return(MAKELPARAM(Item.left + 8, (Item.top + Item.bottom) / 2));
	}

	void click(HWND _hList, LPARAM _lPoint)
	{
		send_message(_hList, WM_LBUTTONDOWN, MK_LBUTTON, _lPoint);
		send_message(_hList, WM_LBUTTONUP, 0, _lPoint);
	}

	// 실제 두 번 누름의 메시지 순서 그대로다: 누름, 뗌, 두 번 누름, 뗌.
	void double_click(HWND _hList, LPARAM _lPoint)
	{
		click(_hList, _lPoint);
		send_message(_hList, WM_LBUTTONDBLCLK, MK_LBUTTON, _lPoint);
		send_message(_hList, WM_LBUTTONUP, 0, _lPoint);
	}

	LRESULT cursel(HWND _hList) { return(send_message(_hList, LB_GETCURSEL, 0, 0)); }
	LRESULT top_index(HWND _hList) { return(send_message(_hList, LB_GETTOPINDEX, 0, 0)); }

	// 아래가 잘린 행의 보이는 부분 가운데 점이다.
	LPARAM partly_visible_point(HWND _hList, int _nRow)
	{
		RECT Item{};
		REQUIRE(send_message(_hList, LB_GETITEMRECT, static_cast<WPARAM>(_nRow),
			reinterpret_cast<LPARAM>(&Item)) != LB_ERR);
		RECT Client{};
		::GetClientRect(_hList, &Client);
		REQUIRE(Item.top + 4 < Client.bottom);
		REQUIRE(Item.bottom > Client.bottom);
		return(MAKELPARAM(Item.left + 8, (Item.top + Client.bottom) / 2));
	}

	// 이 스레드의 키 상태만 바꾼다(실제 입력 아님). 범위를 벗어나면 되돌린다.
	class C_HELD_KEY
	{
	public:
		explicit C_HELD_KEY(int _nKey)
		{
			REQUIRE(::GetKeyboardState(m_Saved) != FALSE);
			BYTE State[256]{};
			std::memcpy(State, m_Saved, sizeof(State));
			State[_nKey] = 0x80;
			REQUIRE(::SetKeyboardState(State) != FALSE);
		}
		~C_HELD_KEY() { ::SetKeyboardState(m_Saved); }
		C_HELD_KEY(const C_HELD_KEY&) = delete;
		C_HELD_KEY& operator=(const C_HELD_KEY&) = delete;

	private:
		BYTE m_Saved[256]{};
	};

	RECT work_area_of(HWND _hWnd)
	{
		MONITORINFO Info{ sizeof(Info) };
		REQUIRE(::GetMonitorInfoW(::MonitorFromWindow(_hWnd, MONITOR_DEFAULTTONEAREST), &Info) != FALSE);
		return(Info.rcWork);
	}
}

TEST_CASE("PLAN-W7-0024 휴지통 문서는 숨고 복구하면 다시 보인다", "[w7-document-navigator][PLAN-W7-0024]")
{
	C_FIXTURE Fixture;
	C_DOCUMENT_NAVIGATOR& Navigator = Fixture.OpenNavigator();
	const std::string sId = Fixture.Create(Navigator, L"복구할 문서");
	Fixture.m_Events.clear();

	REQUIRE(Navigator.TrashDocument(sId).bOk);
	REQUIRE(Fixture.Load(sId).nTrashedAtUs.has_value());
	REQUIRE_FALSE(contains(Navigator.VisibleDocumentIds(), sId));
	REQUIRE(Fixture.m_Events == Ids{ "changed", "state:" + sId });
	// 원본의 "열린 창에서 내리고 새 문서로 채운다"는 이 통지를 받는 앱 결선 몫이다. 결선이
	// 그때 읽는 분류만 확인한다.
	REQUIRE(shell::ClassifyDocumentChange(Fixture.Repo(), sId) == shell::E_DOCUMENT_CHANGE::RemovedSaveUi);

	Navigator.SetView(V::Trashed);
	REQUIRE(Navigator.VisibleDocumentIds() == Ids{ sId });
	REQUIRE(Navigator.RestoreDocument(sId).bOk);
	Navigator.SetView(V::Active);
	REQUIRE_FALSE(Fixture.Load(sId).nTrashedAtUs.has_value());
	REQUIRE(Navigator.VisibleDocumentIds() == Ids{ sId });
	REQUIRE(shell::ClassifyDocumentChange(Fixture.Repo(), sId) == shell::E_DOCUMENT_CHANGE::Alive);
}

TEST_CASE("PLAN-W7-0025 보관과 이름 변경과 제목 필터와 메타데이터를 지원한다", "[w7-document-navigator][PLAN-W7-0025]")
{
	C_FIXTURE Fixture;
	C_DOCUMENT_NAVIGATOR& Navigator = Fixture.OpenNavigator();
	const std::string sId = Fixture.Create(Navigator, L"자료 조사");
	Fixture.Create(Navigator, L"아이디어");
	const std::string sBody = u8s(u8"한글과 emoji \U0001F9ED");
	Fixture.AddCard(sId, sBody);

	REQUIRE(Navigator.RenameDocument(sId, L"조사 자료").bOk);
	::SetWindowTextW(Navigator.SearchHwnd(), L"조사");
	REQUIRE(Navigator.VisibleDocumentIds() == Ids{ sId });
	const std::optional<app::S_DOCUMENT_SUMMARY> Summary = Navigator.Summary(sId);
	REQUIRE(Summary.has_value());
	REQUIRE(Summary->nCardCount == 1);
	REQUIRE(Summary->nCharacterCount == 11);
	REQUIRE(Navigator.ItemText(0).find(L"1개 카드") != std::wstring::npos);
	REQUIRE(Navigator.ItemText(0).find(L"11자") != std::wstring::npos);

	::SetWindowTextW(Navigator.SearchHwnd(), L"");
	REQUIRE(Navigator.VisibleDocumentIds().size() == 2);
	REQUIRE(Navigator.VisibleDocumentIds()[0] == sId);

	REQUIRE(Navigator.ArchiveDocument(sId).bOk);
	REQUIRE_FALSE(contains(Navigator.VisibleDocumentIds(), sId));
	Navigator.SetView(V::Archived);
	REQUIRE(Navigator.VisibleDocumentIds() == Ids{ sId });
	REQUIRE(Navigator.UnarchiveDocument(sId).bOk);
	Navigator.SetView(V::Active);
	REQUIRE(contains(Navigator.VisibleDocumentIds(), sId));
}

TEST_CASE("문서 항목은 제목과 생성 수정 시각과 카드 글자 수의 네 줄이고 표시 설정을 따른다", "[w7-document-navigator][WTL-CAP-FI-042]")
{
	C_FIXTURE Fixture;
	Fixture.m_nStep = 0;
	C_DOCUMENT_NAVIGATOR& Navigator = Fixture.OpenNavigator();
	Fixture.Create(Navigator, L"문서 하나");

	const std::wstring sExpected = L"문서 하나\n생성 2023-11-14 22:13\n수정 2023-11-14 22:13\n0개 카드 · 0자";
	REQUIRE(Navigator.ItemText(0) == sExpected);
	wchar_t szItem[256]{};
	send_message(Navigator.ListHwnd(), LB_GETTEXT, 0, reinterpret_cast<LPARAM>(szItem));
	REQUIRE(std::wstring(szItem) == sExpected);

	Navigator.ApplyDisplaySettings(L"yyyy/MM/dd HH:mm:ss", L"UTC");
	REQUIRE(Navigator.ItemText(0) ==
		L"문서 하나\n생성 2023/11/14 22:13:20\n수정 2023/11/14 22:13:20\n0개 카드 · 0자");
	Navigator.ApplyDisplaySettings(L"yyyy-MM-dd HH:mm:ss", L"system");
	const std::wstring sSystem = Navigator.ItemText(0);
	REQUIRE(sSystem.find(L"생성 2023-11-1") != std::wstring::npos);
	// 원본은 알 수 없는 시간대를 로컬로 되돌린다.
	Navigator.ApplyDisplaySettings(L"yyyy-MM-dd HH:mm:ss", L"Not/AZone");
	REQUIRE(Navigator.ItemText(0) == sSystem);
}

TEST_CASE("문서 명령은 원본 순서로 통지하고 선택을 지키며 걸러진 선택은 되살리지 않는다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	C_DOCUMENT_NAVIGATOR& Navigator = Fixture.OpenNavigator();
	const std::string sAlpha = Fixture.Create(Navigator, L"alpha");
	const std::string sBeta = Fixture.Create(Navigator, L"beta");
	Fixture.m_Events.clear();
	const std::string sGamma = Fixture.Create(Navigator, L"gamma");
	REQUIRE(Fixture.m_Events == Ids{ "changed", "state:" + sGamma, "created:" + sGamma });
	REQUIRE(Navigator.CurrentDocumentId() == sGamma);
	REQUIRE(Navigator.VisibleDocumentIds() == Ids{ sGamma, sBeta, sAlpha });

	select_id(Navigator, sBeta);
	REQUIRE(Navigator.Refresh());
	REQUIRE(Navigator.CurrentDocumentId() == sBeta);
	REQUIRE(send_message(Navigator.ListHwnd(), LB_GETCURSEL, 0, 0) == 1);

	Fixture.m_Events.clear();
	REQUIRE(Navigator.RenameDocument(sAlpha, L"alpha 2").bOk);
	REQUIRE(Fixture.m_Events == Ids{ "changed", "state:" + sAlpha });
	REQUIRE(Navigator.CurrentDocumentId() == sAlpha);
	REQUIRE(Navigator.VisibleDocumentIds() == Ids{ sAlpha, sGamma, sBeta });

	::SetWindowTextW(Navigator.SearchHwnd(), L"  GAM ");
	REQUIRE(Navigator.VisibleDocumentIds() == Ids{ sGamma });
	REQUIRE_FALSE(Navigator.CurrentDocumentId().has_value());
	::SetWindowTextW(Navigator.SearchHwnd(), L"");
	REQUIRE_FALSE(Navigator.CurrentDocumentId().has_value());

	// 옮겨 간 문서는 지금 보기에 없으므로 선택이 남지 않는다.
	select_id(Navigator, sGamma);
	Fixture.m_Events.clear();
	REQUIRE(Navigator.ArchiveDocument(sGamma).bOk);
	REQUIRE(Fixture.m_Events == Ids{ "changed", "state:" + sGamma });
	REQUIRE_FALSE(Navigator.CurrentDocumentId().has_value());

	// 다른 보기에서 만들면 최근 문서로 돌아온다.
	Navigator.SetView(V::Trashed);
	const std::string sDelta = Fixture.Create(Navigator, L"delta");
	REQUIRE(Navigator.CurrentView() == V::Active);
	REQUIRE(send_message(Navigator.ViewHwnd(), CB_GETCURSEL, 0, 0) == 0);
	REQUIRE(Navigator.CurrentDocumentId() == sDelta);
}

TEST_CASE("문서 작업 실패는 원본 등급과 문안으로 보고하고 저장소와 통지를 남기지 않는다", "[w7-document-navigator][WTL-CAP-FI-046]")
{
	C_FIXTURE Fixture;
	C_DOCUMENT_NAVIGATOR& Navigator = Fixture.OpenNavigator();
	const std::string sId = Fixture.Create(Navigator, L"alpha");
	Fixture.m_Events.clear();
	const std::string sBefore = Fixture.Dump();

	shell::S_DOCUMENT_OUTCOME Outcome = Navigator.CreateDocument(std::wstring(L"  \u3000 "));
	REQUIRE_FALSE(Outcome.bOk);
	REQUIRE(Outcome.eSeverity == shell::E_DOCUMENT_MESSAGE::Warning);
	REQUIRE(Outcome.sMessage == L"문서 제목은 비어 있을 수 없습니다.");
	Outcome = Navigator.RenameDocument(sId, L"   ");
	REQUIRE(Outcome.sMessage == L"문서 제목은 비어 있을 수 없습니다.");
	Outcome = Navigator.RenameDocument("missing", L"x");
	REQUIRE(Outcome.eSeverity == shell::E_DOCUMENT_MESSAGE::Warning);
	REQUIRE(Outcome.sMessage == L"'존재하지 않는 문서입니다: missing'");

	Fixture.m_bPreflight = false;
	Outcome = Navigator.ArchiveDocument(sId);
	REQUIRE_FALSE(Outcome.bOk);
	REQUIRE(Outcome.eSeverity == shell::E_DOCUMENT_MESSAGE::Critical);
	REQUIRE(Outcome.sMessage == L"편집을 계속하도록 선택해 문서 작업을 취소했습니다.");
	REQUIRE_FALSE(Navigator.TrashDocument(sId).bOk);
	REQUIRE(Fixture.m_nPreflights == 2);
	REQUIRE(Fixture.Dump() == sBefore);
	REQUIRE(Fixture.m_Events.empty());

	select_id(Navigator, sId);
	press(Navigator, shell::IDC_NAVIGATOR_TRASH);
	REQUIRE(Fixture.m_Messages.size() == 1);
	REQUIRE(Fixture.m_Messages[0].eKind == shell::E_DOCUMENT_MESSAGE::Critical);
	REQUIRE(Fixture.m_Messages[0].sTitle == L"문서 저장 실패");
	REQUIRE(Fixture.m_Messages[0].sText == L"편집을 계속하도록 선택해 문서 작업을 취소했습니다.");

	Fixture.m_InputAnswers = { std::wstring(L"   ") };
	press(Navigator, shell::IDC_NAVIGATOR_NEW);
	REQUIRE(Fixture.m_Messages.back().eKind == shell::E_DOCUMENT_MESSAGE::Warning);
	REQUIRE(Fixture.m_Messages.back().sTitle == L"문서 작업 실패");
	REQUIRE(Fixture.DocumentCount() == 1);

	// 보기·복구·이름 변경은 이탈 게이트를 묻지 않는다.
	REQUIRE(Navigator.RenameDocument(sId, L"alpha 2").bOk);
	REQUIRE(Fixture.m_nPreflights == 3);

	Fixture.m_bPreflight = true;
	Fixture.Execute("CREATE TRIGGER block_update BEFORE UPDATE ON documents "
		"BEGIN SELECT RAISE(ABORT, 'blocked-by-test'); END");
	Fixture.m_Events.clear();
	Fixture.m_Logs.clear();
	Outcome = Navigator.ArchiveDocument(sId);
	REQUIRE_FALSE(Outcome.bOk);
	REQUIRE(Outcome.eSeverity == shell::E_DOCUMENT_MESSAGE::Critical);
	REQUIRE(Outcome.sMessage.find(L"blocked-by-test") != std::wstring::npos);
	REQUIRE(Fixture.m_Logs.size() == 1);
	REQUIRE(Fixture.m_Logs[0].find(L"문서 보관 저장에 실패했습니다") == 0);
	REQUIRE(Fixture.m_Events.empty());
	REQUIRE_FALSE(Fixture.Load(sId).nArchivedAtUs.has_value());
}

TEST_CASE("문서 보기마다 원본의 단추만 보이고 펼친 보기 취소는 반영하지 않는다", "[w7-document-navigator][WTL-CAP-FI-041][WTL-CAP-FI-052]")
{
	C_FIXTURE Fixture;
	C_DOCUMENT_NAVIGATOR& Navigator = Fixture.OpenNavigator();
	const auto button = [&Navigator](UINT _nId) { return(Navigator.ControlHwnd(_nId)); };
	const auto visible = [&button]()
	{
		std::vector<std::wstring> Result;
		for (UINT nId = shell::IDC_NAVIGATOR_NEW; nId <= shell::IDC_NAVIGATOR_PURGE; ++nId)
		{
			if (!shown(button(nId))) { continue; }
			REQUIRE(::IsWindowEnabled(button(nId)) != FALSE);
			Result.push_back(text_of(button(nId)));
		}
		return(Result);
	};
	using Texts = std::vector<std::wstring>;

	REQUIRE(send_message(Navigator.ViewHwnd(), CB_GETCOUNT, 0, 0) == 3);
	for (int nIndex = 0; nIndex < 3; ++nIndex)
	{
		wchar_t szItem[32]{};
		send_message(Navigator.ViewHwnd(), CB_GETLBTEXT, static_cast<WPARAM>(nIndex), reinterpret_cast<LPARAM>(szItem));
		REQUIRE(std::wstring(szItem) == Texts{ L"최근 문서", L"보관함", L"휴지통" }[static_cast<std::size_t>(nIndex)]);
	}

	REQUIRE(visible() == Texts{ L"새 문서", L"이름 변경", L"보관", L"휴지통" });
	REQUIRE(Navigator.TabStops() == std::vector<HWND>{ Navigator.SearchHwnd(), Navigator.ViewHwnd(),
		Navigator.ListHwnd(), button(shell::IDC_NAVIGATOR_NEW), button(shell::IDC_NAVIGATOR_RENAME),
		button(shell::IDC_NAVIGATOR_ARCHIVE), button(shell::IDC_NAVIGATOR_TRASH) });

	send_message(Navigator.ViewHwnd(), CB_SETCURSEL, 1, 0);
	notify_view(Navigator, CBN_SELCHANGE);
	REQUIRE(Navigator.CurrentView() == V::Archived);
	REQUIRE(visible() == Texts{ L"새 문서", L"이름 변경", L"휴지통", L"보관 해제" });

	send_message(Navigator.ViewHwnd(), CB_SETCURSEL, 2, 0);
	notify_view(Navigator, CBN_SELCHANGE);
	REQUIRE(Navigator.CurrentView() == V::Trashed);
	REQUIRE(visible() == Texts{ L"새 문서", L"복구", L"완전 삭제…" });
	// 보이는 단추가 행 폭을 나눠 갖는다.
	RECT New{};
	RECT Restore{};
	RECT Purge{};
	::GetWindowRect(button(shell::IDC_NAVIGATOR_NEW), &New);
	::GetWindowRect(button(shell::IDC_NAVIGATOR_RESTORE), &Restore);
	::GetWindowRect(button(shell::IDC_NAVIGATOR_PURGE), &Purge);
	REQUIRE(New.right - New.left == 320 - 2 * 9);
	REQUIRE(Restore.left == New.left);
	REQUIRE(Purge.right == New.right);
	REQUIRE(Purge.left - Restore.right == 6);

	notify_view(Navigator, CBN_DROPDOWN);
	send_message(Navigator.ViewHwnd(), CB_SETCURSEL, 0, 0);
	notify_view(Navigator, CBN_SELENDCANCEL);
	notify_view(Navigator, CBN_CLOSEUP);
	REQUIRE(Navigator.CurrentView() == V::Trashed);
	REQUIRE(send_message(Navigator.ViewHwnd(), CB_GETCURSEL, 0, 0) == 2);

	notify_view(Navigator, CBN_DROPDOWN);
	send_message(Navigator.ViewHwnd(), CB_SETCURSEL, 0, 0);
	notify_view(Navigator, CBN_CLOSEUP);
	REQUIRE(Navigator.CurrentView() == V::Active);
}

TEST_CASE("문서 단추는 원본 입력 문안으로 묻고 지금 선택한 문서에만 작용한다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	C_DOCUMENT_NAVIGATOR& Navigator = Fixture.OpenNavigator();

	press(Navigator, shell::IDC_NAVIGATOR_NEW);
	REQUIRE(Fixture.DocumentCount() == 0);
	REQUIRE(Fixture.m_Inputs.size() == 1);
	REQUIRE(Fixture.m_Inputs[0].sTitle == L"새 문서");
	REQUIRE(Fixture.m_Inputs[0].sLabel == L"문서 제목");
	REQUIRE(Fixture.m_Inputs[0].sInitial.empty());

	Fixture.m_InputAnswers = { std::wstring(L" 셋 ") };
	press(Navigator, shell::IDC_NAVIGATOR_NEW);
	REQUIRE(Fixture.DocumentCount() == 1);
	const std::string sId = *Navigator.CurrentDocumentId();
	REQUIRE(Fixture.Load(sId).sTitle == u8s(u8"셋"));

	Fixture.m_InputAnswers = { std::wstring(L"바꿈") };
	press(Navigator, shell::IDC_NAVIGATOR_RENAME);
	REQUIRE(Fixture.m_Inputs.back().sTitle == L"문서 이름 변경");
	REQUIRE(Fixture.m_Inputs.back().sLabel == L"문서 제목");
	REQUIRE(Fixture.m_Inputs.back().sInitial == L"셋");
	REQUIRE(Fixture.Load(sId).sTitle == u8s(u8"바꿈"));
	// 입력 취소는 아무것도 바꾸지 않는다.
	const std::string sBefore = Fixture.Dump();
	press(Navigator, shell::IDC_NAVIGATOR_RENAME);
	REQUIRE(Fixture.Dump() == sBefore);
	REQUIRE(Fixture.m_Messages.empty());

	// 선택이 없으면 묻지도 바꾸지도 않는다.
	select_row(Navigator, -1);
	const std::size_t nAsked = Fixture.m_Inputs.size();
	Fixture.m_Events.clear();
	press(Navigator, shell::IDC_NAVIGATOR_RENAME);
	press(Navigator, shell::IDC_NAVIGATOR_ARCHIVE);
	press(Navigator, shell::IDC_NAVIGATOR_TRASH);
	REQUIRE(Fixture.m_Inputs.size() == nAsked);
	REQUIRE(Fixture.m_Events.empty());
	REQUIRE(Fixture.Dump() == sBefore);

	select_id(Navigator, sId);
	press(Navigator, shell::IDC_NAVIGATOR_ARCHIVE);
	REQUIRE(Fixture.Load(sId).nArchivedAtUs.has_value());
	Navigator.SetView(V::Archived);
	select_id(Navigator, sId);
	press(Navigator, shell::IDC_NAVIGATOR_RESTORE);
	REQUIRE_FALSE(Fixture.Load(sId).nArchivedAtUs.has_value());

	Navigator.SetView(V::Active);
	select_id(Navigator, sId);
	press(Navigator, shell::IDC_NAVIGATOR_TRASH);
	REQUIRE(Fixture.Load(sId).nTrashedAtUs.has_value());
	Navigator.SetView(V::Trashed);
	select_id(Navigator, sId);
	Fixture.m_Events.clear();
	const std::string sTrashed = Fixture.Dump();
	press(Navigator, shell::IDC_NAVIGATOR_PURGE);
	// 내비게이터는 삭제를 요청만 한다.
	REQUIRE(Fixture.m_Events == Ids{ "purge:" + sId });
	REQUIRE(Fixture.Dump() == sTrashed);
	press(Navigator, shell::IDC_NAVIGATOR_RESTORE);
	REQUIRE_FALSE(Fixture.Load(sId).nTrashedAtUs.has_value());

	Navigator.SetView(V::Active);
	select_id(Navigator, sId);
	Fixture.m_Events.clear();
	press(Navigator, shell::IDC_NAVIGATOR_PURGE);
	REQUIRE(Fixture.m_Events.empty());
}

TEST_CASE("문서 검색 상자는 자리표시와 지움 단추와 전체 선택을 갖는다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	C_DOCUMENT_NAVIGATOR& Navigator = Fixture.OpenNavigator();
	Fixture.Create(Navigator, L"alpha");
	const HWND hSearch = Navigator.SearchHwnd();
	const HWND hClear = Navigator.ControlHwnd(shell::IDC_NAVIGATOR_CLEAR);
	const HWND hPlaceholder = ::FindWindowExW(hSearch, nullptr, L"STATIC", nullptr);
	REQUIRE(hPlaceholder != nullptr);
	REQUIRE(text_of(hPlaceholder) == L"문서 제목 검색");
	REQUIRE(shown(hPlaceholder));
	REQUIRE_FALSE(shown(hClear));

	::SetWindowTextW(hSearch, L"zzz");
	REQUIRE(Navigator.VisibleDocumentIds().empty());
	REQUIRE_FALSE(shown(hPlaceholder));
	REQUIRE(shown(hClear));
	send_message(hSearch, WM_CHAR, 1, 0);
	DWORD nStart = 9;
	DWORD nEnd = 9;
	send_message(hSearch, EM_GETSEL, reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd));
	REQUIRE(nStart == 0);
	REQUIRE(nEnd == 3);

	send_message(Navigator.Hwnd(), WM_COMMAND, MAKEWPARAM(shell::IDC_NAVIGATOR_CLEAR, BN_CLICKED),
		reinterpret_cast<LPARAM>(hClear));
	REQUIRE(text_of(hSearch).empty());
	REQUIRE(Navigator.VisibleDocumentIds().size() == 1);
	REQUIRE(shown(hPlaceholder));
	REQUIRE_FALSE(shown(hClear));
}

TEST_CASE("문서 목록 창의 Tab 순환과 초점 current 와 기본 단추는 원본과 같다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	const std::string sFirst = Fixture.Seed("first");
	const std::string sSecond = Fixture.Seed("second");
	C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
	REQUIRE_FALSE(Dialog.IsVisible());
	Dialog.Open();
	C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
	const HWND hNew = Navigator.ControlHwnd(shell::IDC_NAVIGATOR_NEW);
	const HWND hRename = Navigator.ControlHwnd(shell::IDC_NAVIGATOR_RENAME);
	REQUIRE(Dialog.IsVisible());
	REQUIRE(text_of(Dialog.Hwnd()) == L"문서 목록");
	REQUIRE(text_of(Dialog.OpenNewHwnd()) == L"새 창에서 열기");
	REQUIRE(::GetFocus() == Navigator.SearchHwnd());
	REQUIRE(Dialog.DefaultButton() == hNew);
	REQUIRE(is_default(hNew));
	RECT Client{};
	::GetClientRect(Dialog.Hwnd(), &Client);
	const int nDpi = static_cast<int>(::GetDpiForWindow(Dialog.Hwnd()));
	REQUIRE(Client.right == ::MulDiv(314, nDpi, 96));
	REQUIRE(Client.bottom == ::MulDiv(359, nDpi, 96));
	REQUIRE_FALSE(Navigator.CurrentDocumentId().has_value());

	std::vector<HWND> Order;
	for (int nStep = 0; nStep < 8; ++nStep)
	{
		key(::GetFocus(), VK_TAB);
		Order.push_back(::GetFocus());
	}
	REQUIRE(Order == std::vector<HWND>{ Navigator.ViewHwnd(), Navigator.ListHwnd(), hNew, hRename,
		Navigator.ControlHwnd(shell::IDC_NAVIGATOR_ARCHIVE), Navigator.ControlHwnd(shell::IDC_NAVIGATOR_TRASH),
		Dialog.OpenNewHwnd(), Navigator.SearchHwnd() });
	// 목록이 초점을 받으면 선택 표시 없이 첫 행이 current 다.
	REQUIRE(Navigator.CurrentDocumentId() == sSecond);
	REQUIRE(send_message(Navigator.ListHwnd(), LB_GETCURSEL, 0, 0) == LB_ERR);

	// 이 스레드의 키 상태만 바꾼다(실제 입력 아님).
	BYTE State[256]{};
	REQUIRE(::GetKeyboardState(State) != FALSE);
	const BYTE nShift = State[VK_SHIFT];
	State[VK_SHIFT] = 0x80;
	REQUIRE(::SetKeyboardState(State) != FALSE);
	key(Navigator.SearchHwnd(), VK_TAB);
	const HWND hBackward = ::GetFocus();
	State[VK_SHIFT] = nShift;
	REQUIRE(::SetKeyboardState(State) != FALSE);
	REQUIRE(hBackward == Dialog.OpenNewHwnd());

	::SetFocus(hRename);
	REQUIRE(Dialog.DefaultButton() == hRename);
	REQUIRE(is_default(hRename));
	REQUIRE_FALSE(is_default(hNew));
	::SetFocus(Navigator.ListHwnd());
	REQUIRE(Dialog.DefaultButton() == hNew);
	REQUIRE_FALSE(is_default(hRename));

	// Escape 는 창을 숨기고 검색어와 상태를 남긴다. 다시 열면 초점이 제자리다.
	::SetWindowTextW(Navigator.SearchHwnd(), L"fir");
	::SetFocus(hRename);
	key(hRename, VK_ESCAPE);
	REQUIRE_FALSE(Dialog.IsVisible());
	REQUIRE(text_of(Navigator.SearchHwnd()) == L"fir");
	Dialog.Open();
	REQUIRE(::GetFocus() == hRename);
	REQUIRE(Navigator.VisibleDocumentIds() == Ids{ sFirst });
	send_message(Dialog.Hwnd(), WM_CLOSE, 0, 0);
	REQUIRE_FALSE(Dialog.IsVisible());
	REQUIRE(::IsWindow(Dialog.Hwnd()) != FALSE);
}

TEST_CASE("문서 목록 창의 Enter 는 열기 뒤 창이 남으면 기본 단추까지 누른다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	const std::string sId = Fixture.Seed("only");
	C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
	Dialog.Open();
	C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();

	::SetFocus(Navigator.ListHwnd());
	key(Navigator.ListHwnd(), VK_RETURN);
	REQUIRE(Fixture.m_Events == Ids{ "open:" + sId });
	REQUIRE(Fixture.m_Inputs.size() == 1);
	REQUIRE(Fixture.m_Inputs.back().sTitle == L"새 문서");

	Fixture.m_Events.clear();
	Fixture.m_Inputs.clear();
	Fixture.m_bHideOnOpen = true;
	key(Navigator.ListHwnd(), VK_RETURN);
	REQUIRE(Fixture.m_Events == Ids{ "open:" + sId });
	REQUIRE(Fixture.m_Inputs.empty());
	REQUIRE_FALSE(Dialog.IsVisible());
	Fixture.m_bHideOnOpen = false;

	Dialog.Open();
	for (const HWND hFrom : { Navigator.SearchHwnd(), Navigator.ViewHwnd() })
	{
		Fixture.m_Events.clear();
		Fixture.m_Inputs.clear();
		::SetFocus(hFrom);
		key(hFrom, VK_RETURN);
		REQUIRE(Fixture.m_Events.empty());
		REQUIRE(Fixture.m_Inputs.size() == 1);
		REQUIRE(Fixture.m_Inputs.back().sTitle == L"새 문서");
	}

	select_id(Navigator, sId);
	Fixture.m_Inputs.clear();
	const HWND hRename = Navigator.ControlHwnd(shell::IDC_NAVIGATOR_RENAME);
	::SetFocus(hRename);
	key(hRename, VK_RETURN);
	REQUIRE(Fixture.m_Inputs.size() == 1);
	REQUIRE(Fixture.m_Inputs.back().sTitle == L"문서 이름 변경");

	::SetFocus(Dialog.OpenNewHwnd());
	key(Dialog.OpenNewHwnd(), VK_RETURN);
	REQUIRE(Fixture.m_Events == Ids{ "window:" + sId });
	Fixture.m_Events.clear();
	send_message(Dialog.Hwnd(), WM_COMMAND, MAKEWPARAM(shell::IDC_DOCUMENT_LIST_OPEN_NEW, BN_CLICKED),
		reinterpret_cast<LPARAM>(Dialog.OpenNewHwnd()));
	REQUIRE(Fixture.m_Events == Ids{ "window:" + sId });
	// 선택이 없으면 새 창 요청을 내지 않는다.
	select_row(Navigator, -1);
	Fixture.m_Events.clear();
	Dialog.RequestOpenInNewWindow();
	REQUIRE(Fixture.m_Events.empty());

	// 창이 넘겨주는 신호는 다섯이고 documents_changed 는 내보내지 않는다.
	Fixture.m_InputAnswers = { std::wstring(L"made") };
	press(Navigator, shell::IDC_NAVIGATOR_NEW);
	const std::string sMade = *Navigator.CurrentDocumentId();
	REQUIRE(Fixture.m_Events == Ids{ "state:" + sMade, "created:" + sMade });
	REQUIRE(Navigator.TrashDocument(sMade).bOk);
	Navigator.SetView(V::Trashed);
	select_id(Navigator, sMade);
	Fixture.m_Events.clear();
	press(Navigator, shell::IDC_NAVIGATOR_PURGE);
	REQUIRE(Fixture.m_Events == Ids{ "purge:" + sMade });
}

TEST_CASE("문서 목록의 두 번 누름은 열기를 두 번 내고 오른쪽 누름은 선택만 옮긴다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	const std::string sFirst = Fixture.Seed("first");
	const std::string sSecond = Fixture.Seed("second");
	C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
	Dialog.Open();
	C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
	const HWND hList = Navigator.ListHwnd();

	// 원본은 두 신호를 모두 연결해 두 번 누름이 열기를 두 번 낸다.
	double_click(hList, row_point(hList, 1));
	REQUIRE(Fixture.m_Events == Ids{ "open:" + sFirst, "open:" + sFirst });
	REQUIRE(Fixture.m_Inputs.empty());
	REQUIRE(Navigator.CurrentDocumentId() == sFirst);

	// 첫 통지가 목록을 다시 채우면 두 번째는 대상이 없다.
	Fixture.m_Events.clear();
	Fixture.m_bRefreshOnOpen = true;
	double_click(hList, row_point(hList, 0));
	REQUIRE(Fixture.m_Events == Ids{ "open:" + sSecond });
	Fixture.m_bRefreshOnOpen = false;

	RECT Last{};
	send_message(hList, LB_GETITEMRECT, 1, reinterpret_cast<LPARAM>(&Last));
	RECT Client{};
	::GetClientRect(hList, &Client);
	REQUIRE(Last.bottom + 4 < Client.bottom);
	const LPARAM lBlank = MAKELPARAM(8, Last.bottom + 3);
	Fixture.m_Events.clear();
	select_id(Navigator, sSecond);
	double_click(hList, lBlank);
	REQUIRE(Fixture.m_Events.empty());

	select_id(Navigator, sSecond);
	send_message(hList, WM_RBUTTONDOWN, MK_RBUTTON, row_point(hList, 1));
	REQUIRE(Navigator.CurrentDocumentId() == sFirst);
	REQUIRE(send_message(hList, LB_GETCURSEL, 0, 0) == 1);
	send_message(hList, WM_RBUTTONDOWN, MK_RBUTTON, lBlank);
	REQUIRE(Navigator.CurrentDocumentId() == sFirst);
	REQUIRE(Fixture.m_Events.empty());
}

TEST_CASE("문서 목록은 네 줄 행을 그리고 선택과 교대 행을 칠하며 긴 제목을 자르지 않는다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	C_DOCUMENT_NAVIGATOR& Navigator = Fixture.OpenNavigator();
	const std::wstring sLong(160, L'W');
	Fixture.Create(Navigator, L"first");
	Fixture.Create(Navigator, sLong.c_str());
	const HWND hList = Navigator.ListHwnd();
	const int nDpi = static_cast<int>(::GetDpiForWindow(Navigator.Hwnd()));
	const int nHeight = static_cast<int>(send_message(hList, LB_GETITEMHEIGHT, 0, 0));
	REQUIRE(nHeight >= ::MulDiv(4 * 12 + 2, nDpi, 96));
	REQUIRE(nHeight <= ::MulDiv(4 * 20 + 2, nDpi, 96));
	RECT Client{};
	::GetClientRect(hList, &Client);
	REQUIRE(send_message(hList, LB_GETHORIZONTALEXTENT, 0, 0) > Client.right);

	// 툴팁은 그 행의 제목이다.
	send_message(hList, WM_MOUSEMOVE, 0, row_point(hList, 0));
	TTTOOLINFOW Tool{};
	Tool.cbSize = TTTOOLINFOW_V1_SIZE;
	Tool.hwnd = hList;
	Tool.uId = 1;
	std::vector<wchar_t> Tip(1024, L'\0');
	Tool.lpszText = Tip.data();
	send_message(Navigator.TooltipHwnd(), TTM_GETTEXTW, Tip.size(), reinterpret_cast<LPARAM>(&Tool));
	REQUIRE(std::wstring(Tip.data()) == sLong);
	send_message(hList, WM_MOUSEMOVE, 0, row_point(hList, 1));
	std::fill(Tip.begin(), Tip.end(), L'\0');
	send_message(Navigator.TooltipHwnd(), TTM_GETTEXTW, Tip.size(), reinterpret_cast<LPARAM>(&Tool));
	REQUIRE(std::wstring(Tip.data()) == L"first");

	const int nWidth = Client.right;
	const HDC hScreen = ::GetDC(nullptr);
	const HDC hMemory = ::CreateCompatibleDC(hScreen);
	BITMAPINFO Info{};
	Info.bmiHeader.biSize = sizeof(Info.bmiHeader);
	Info.bmiHeader.biWidth = nWidth;
	Info.bmiHeader.biHeight = -Client.bottom;
	Info.bmiHeader.biPlanes = 1;
	Info.bmiHeader.biBitCount = 32;
	Info.bmiHeader.biCompression = BI_RGB;
	void* pBits = nullptr;
	const HBITMAP hBitmap = ::CreateDIBSection(hScreen, &Info, DIB_RGB_COLORS, &pBits, nullptr, 0);
	REQUIRE(hBitmap != nullptr);
	const HGDIOBJ hOld = ::SelectObject(hMemory, hBitmap);

	const auto draw = [&](UINT _nRow, UINT _nState)
	{
		DRAWITEMSTRUCT Draw{};
		Draw.CtlType = ODT_LISTBOX;
		Draw.CtlID = shell::IDC_NAVIGATOR_LIST;
		Draw.itemID = _nRow;
		Draw.itemAction = ODA_DRAWENTIRE;
		Draw.itemState = _nState;
		Draw.hwndItem = hList;
		Draw.hDC = hMemory;
		Draw.rcItem = RECT{ 0, 0, nWidth, nHeight };
		send_message(Navigator.Hwnd(), WM_DRAWITEM, shell::IDC_NAVIGATOR_LIST, reinterpret_cast<LPARAM>(&Draw));
		::GdiFlush();
	};
	// 배경은 오른쪽 위 귀퉁이에서 읽고, 글자는 배경과 다른 화소 수로 센다.
	const auto back = [&]() { return(::GetPixel(hMemory, nWidth - 2, 1)); };
	const auto ink_in_line = [&](int _nLine)
	{
		const COLORREF nBack = back();
		const int nTop = _nLine * nHeight / 4;
		const int nBottom = (_nLine + 1) * nHeight / 4;
		int nCount = 0;
		for (int nY = nTop; nY < nBottom; ++nY)
		{
			for (int nX = 0; nX < 120; ++nX)
			{
				if (::GetPixel(hMemory, nX, nY) != nBack) { ++nCount; }
			}
		}
		return(nCount);
	};

	draw(1, 0);
	const COLORREF nAlternate = back();
	for (int nLine = 0; nLine < 4; ++nLine) { REQUIRE(ink_in_line(nLine) > 0); }
	draw(0, 0);
	REQUIRE(back() == ::GetSysColor(COLOR_WINDOW));
	REQUIRE(nAlternate != ::GetSysColor(COLOR_WINDOW));
	draw(0, ODS_SELECTED);
	REQUIRE(back() == ::GetSysColor(COLOR_HIGHLIGHT));
	REQUIRE(ink_in_line(0) > 0);
	// 항목이 없는 그리기 요청(빈 목록의 초점 표시)은 글자를 그리지 않는다.
	draw(static_cast<UINT>(-1), 0);
	REQUIRE(ink_in_line(0) == 0);

	::SelectObject(hMemory, hOld);
	::DeleteObject(hBitmap);
	::DeleteDC(hMemory);
	::ReleaseDC(nullptr, hScreen);
}

TEST_CASE("문서 완전 삭제는 순서대로 묻고 어느 단계를 거절해도 저장소를 바꾸지 않는다", "[w7-document-navigator][WTL-CAP-FI-051]")
{
	C_FIXTURE Fixture;
	const std::string sId = Fixture.Seed("trash me");
	Fixture.AddCard(sId, "body");
	const std::string sKeep = Fixture.Seed("keep");
	{
		domain::S_DOCUMENT Document = Fixture.Load(sId);
		Document.nTrashedAtUs = Fixture.m_nNow;
		REQUIRE(Fixture.Repo().UpdateDocument(Document) == storage::E_REPO_RESULT::Ok);
	}
	const std::int64_t nPurgeNow = Fixture.m_nNow + DAY_US;
	app::C_PURGE_SERVICE Purge(Fixture.Db(), Fixture.Repo(), [nPurgeNow]() { return(nPurgeNow); });

	std::optional<std::int64_t> nDays{ 0 };
	Ids Purged;
	shell::S_DOCUMENT_PURGE_CONTEXT Context;
	Context.pDatabase = &Fixture.Db();
	Context.pService = &Purge;
	Context.Prompts = Fixture.Prompts();
	Context.DestructivePreflight = [&Fixture](const std::string&)
	{ ++Fixture.m_nPreflights; return(Fixture.m_bPreflight); };
	Context.RetentionDays = [&nDays]() { return(nDays); };
	Context.Purged = [&Purged](const std::string& _sId) { Purged.push_back(_sId); };
	Context.Log = [&Fixture](const std::wstring& _sText) { Fixture.m_Logs.push_back(_sText); };
	const auto run = [&](const std::string& _sId)
	{ return(shell::RunDocumentPurge(Fixture.Host(), _sId, Context)); };
	using F = shell::E_DOCUMENT_PURGE_FLOW;
	const std::string sBefore = Fixture.Dump();

	Fixture.m_ConfirmAnswers = { false };
	REQUIRE(run(sId) == F::Declined);
	REQUIRE(Fixture.m_Confirms.size() == 1);
	REQUIRE(Fixture.m_Confirms[0].sTitle == L"비가역 문서 완전 삭제");
	REQUIRE(Fixture.m_Confirms[0].sText == L"문서의 카드·초안·리비전·이력을 모두 물리 삭제합니다. 계속할까요?");
	REQUIRE(Fixture.m_Inputs.empty());

	for (const std::optional<std::wstring>& sTyped : std::vector<std::optional<std::wstring>>{
		std::nullopt, L"", L"purge", L" PURGE", L"PURGE " })
	{
		Fixture.m_ConfirmAnswers = { true };
		Fixture.m_InputAnswers = { sTyped };
		REQUIRE(run(sId) == F::Declined);
	}
	REQUIRE(Fixture.m_Inputs.back().sTitle == L"문서 완전 삭제 재확인");
	REQUIRE(Fixture.m_Inputs.back().sLabel == L"되돌릴 수 없습니다. PURGE를 입력하세요.");
	REQUIRE(Fixture.m_Inputs.back().sInitial.empty());
	REQUIRE(Fixture.m_nPreflights == 0);

	const auto accept = [&Fixture]()
	{
		Fixture.m_ConfirmAnswers = { true };
		Fixture.m_InputAnswers = { std::wstring(L"PURGE") };
	};
	Fixture.m_bPreflight = false;
	accept();
	REQUIRE(run(sId) == F::Blocked);
	REQUIRE(Fixture.m_nPreflights == 1);
	REQUIRE(Fixture.m_Messages.empty());
	Fixture.m_bPreflight = true;

	nDays.reset();
	accept();
	REQUIRE(run(sId) == F::Failed);
	REQUIRE(Fixture.m_Messages.empty());

	const auto failure = [&](const std::string& _sTarget, const std::wstring& _sExpected)
	{
		Fixture.m_Messages.clear();
		accept();
		REQUIRE(run(_sTarget) == F::Failed);
		REQUIRE(Fixture.m_Messages.size() == 1);
		REQUIRE(Fixture.m_Messages[0].eKind == shell::E_DOCUMENT_MESSAGE::Critical);
		REQUIRE(Fixture.m_Messages[0].sTitle == L"문서 완전 삭제 실패");
		REQUIRE(Fixture.m_Messages[0].sText == _sExpected);
		REQUIRE(Fixture.m_Logs.back() == L"문서 purge에 실패했습니다: " + _sExpected);
	};
	nDays = 30;
	failure(sId, L"휴지통 보존 기간이 지나지 않은 문서입니다.");
	nDays = -1;
	failure(sId, L"휴지통 보존 기간은 0일 이상이어야 합니다.");
	nDays = 0;
	failure(sKeep, L"휴지통에 있는 문서만 purge할 수 있습니다.");
	failure("missing", L"'존재하지 않는 문서입니다: missing'");

	// 대화상자 실행기가 없으면 거절로 본다.
	shell::S_DOCUMENT_PURGE_CONTEXT Bare = Context;
	Bare.Prompts = {};
	REQUIRE(shell::RunDocumentPurge(Fixture.Host(), sId, Bare) == F::Declined);

	REQUIRE(Fixture.Dump() == sBefore);
	REQUIRE(Purged.empty());

	Fixture.m_Messages.clear();
	accept();
	REQUIRE(run(sId) == F::Purged);
	REQUIRE(Purged == Ids{ sId });
	REQUIRE(Fixture.m_Messages.empty());
	domain::S_DOCUMENT Gone;
	REQUIRE(Fixture.Repo().GetDocument(sId, &Gone) == storage::E_REPO_RESULT::NotFound);
	REQUIRE(Fixture.Load(sKeep).sTitle == "keep");
}

namespace
{
	// 모달 대화상자의 메시지 루프 안에서 도는 스레드 타이머로 그 대화상자를 다룬다.
	std::function<void(HWND)> g_DialogAction;
	int g_nDialogsSeen = 0;

	BOOL CALLBACK find_dialog(HWND _hWnd, LPARAM _lParam)
	{
		wchar_t szClass[32]{};
		::GetClassNameW(_hWnd, szClass, 32);
		if (::wcscmp(szClass, L"#32770") == 0 && ::IsWindowVisible(_hWnd))
		{
			*reinterpret_cast<HWND*>(_lParam) = _hWnd;
			return(FALSE);
		}
		return(TRUE);
	}

	void CALLBACK dialog_timer(HWND, UINT, UINT_PTR _nTimer, DWORD)
	{
		HWND hDialog = nullptr;
		::EnumThreadWindows(::GetCurrentThreadId(), &find_dialog, reinterpret_cast<LPARAM>(&hDialog));
		if (!hDialog) { return; }
		::KillTimer(nullptr, _nTimer);
		++g_nDialogsSeen;
		g_DialogAction(hDialog);
	}

	// 대화상자를 여는 호출 전에 건다. 단언은 호출이 돌아온 뒤에 한다.
	void on_dialog(std::function<void(HWND)> _Action)
	{
		g_DialogAction = std::move(_Action);
		REQUIRE(::SetTimer(nullptr, 0, 20, &dialog_timer) != 0);
	}
}

TEST_CASE("제품용 문서 대화상자는 아니요가 기본이고 취소는 거절이며 입력은 처음 값을 선택한다", "[w7-document-navigator]")
{
	pynote::harness::TestWindow Owner(pynote::harness::TestWindowOptions{ L"W7 prompt owner", 400, 300, true });
	pynote::harness::TestWindow Other(pynote::harness::TestWindowOptions{ L"W7 prompt other", 200, 150, true });
	const shell::S_DOCUMENT_PROMPTS Prompts = shell::MakeWin32DocumentPrompts(::GetModuleHandleW(nullptr));
	g_nDialogsSeen = 0;

	std::wstring sTitle;
	std::wstring sText;
	std::wstring sYes;
	std::wstring sNo;
	LRESULT nDefault = 0;
	bool bOtherEnabled = true;
	bool bOwnerEnabled = true;
	on_dialog([&](HWND _hDialog)
	{
		sTitle = text_of(_hDialog);
		sText = text_of(::GetDlgItem(_hDialog, 100));
		sYes = text_of(::GetDlgItem(_hDialog, IDYES));
		sNo = text_of(::GetDlgItem(_hDialog, IDNO));
		nDefault = ::SendMessageW(_hDialog, DM_GETDEFID, 0, 0);
		bOtherEnabled = ::IsWindowEnabled(Other.hwnd()) != FALSE;
		bOwnerEnabled = ::IsWindowEnabled(Owner.hwnd()) != FALSE;
		::SendMessageW(_hDialog, WM_COMMAND, IDNO, 0);
	});
	REQUIRE_FALSE(Prompts.ConfirmDefaultNo(Owner.hwnd(), L"확인 제목", L"확인 본문"));
	REQUIRE(g_nDialogsSeen == 1);
	REQUIRE(sTitle == L"확인 제목");
	REQUIRE(sText == L"확인 본문");
	REQUIRE(sYes == L"&Yes");
	REQUIRE(sNo == L"&No");
	REQUIRE(HIWORD(nDefault) == DC_HASDEFID);
	REQUIRE(LOWORD(nDefault) == IDNO);
	REQUIRE_FALSE(bOwnerEnabled);
	REQUIRE_FALSE(bOtherEnabled);
	REQUIRE(::IsWindowEnabled(Owner.hwnd()) != FALSE);
	REQUIRE(::IsWindowEnabled(Other.hwnd()) != FALSE);

	const auto confirm_with = [&](UINT _uMessage, WPARAM _wParam)
	{
		on_dialog([=](HWND _hDialog) { ::SendMessageW(_hDialog, _uMessage, _wParam, 0); });
		return(Prompts.ConfirmDefaultNo(Owner.hwnd(), L"t", L"x"));
	};
	REQUIRE_FALSE(confirm_with(WM_COMMAND, IDCANCEL));
	REQUIRE_FALSE(confirm_with(WM_CLOSE, 0));
	REQUIRE(confirm_with(WM_COMMAND, IDYES));

	std::wstring sLabel;
	std::wstring sInitial;
	DWORD nStart = 9;
	DWORD nEnd = 0;
	on_dialog([&](HWND _hDialog)
	{
		sLabel = text_of(::GetDlgItem(_hDialog, 100));
		const HWND hEdit = ::GetDlgItem(_hDialog, 101);
		sInitial = text_of(hEdit);
		::SendMessageW(hEdit, EM_GETSEL, reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd));
		::SetWindowTextW(hEdit, L"새 값");
		::SendMessageW(_hDialog, WM_COMMAND, IDOK, 0);
	});
	const std::optional<std::wstring> sAccepted = Prompts.InputText(Owner.hwnd(), L"제목", L"문서 제목", L"이전 값");
	REQUIRE(sAccepted == std::optional<std::wstring>{ L"새 값" });
	REQUIRE(sLabel == L"문서 제목");
	REQUIRE(sInitial == L"이전 값");
	REQUIRE(nStart == 0);
	REQUIRE(nEnd == 4);
	on_dialog([](HWND _hDialog) { ::SendMessageW(_hDialog, WM_COMMAND, IDCANCEL, 0); });
	REQUIRE_FALSE(Prompts.InputText(Owner.hwnd(), L"제목", L"문서 제목", L"이전 값").has_value());

	on_dialog([&](HWND _hDialog)
	{
		sTitle = text_of(_hDialog);
		::SendMessageW(_hDialog, WM_CLOSE, 0, 0);
	});
	Prompts.Message(Owner.hwnd(), shell::E_DOCUMENT_MESSAGE::Warning, L"문서 작업 실패", L"본문");
	REQUIRE(sTitle == L"문서 작업 실패");
	REQUIRE(g_nDialogsSeen == 7);
}

TEST_CASE("일부만 보이는 행의 두 번 누름은 누른 문서를 열고 목록을 밀지 않는다", "[w7-document-navigator]")
{
	// 3개는 뒤에 행이 없고 4개는 뒤에 행이 있다.
	for (const int nCount : { 3, 4 })
	{
		CAPTURE(nCount);
		C_FIXTURE Fixture;
		for (int nIndex = 0; nIndex < nCount; ++nIndex) { Fixture.Seed("doc " + std::to_string(nIndex)); }
		C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
		Dialog.Open();
		C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
		const HWND hList = Navigator.ListHwnd();
		::SetFocus(hList);
		const Ids Visible = Navigator.VisibleDocumentIds();

		double_click(hList, partly_visible_point(hList, 2));

		CHECK(Fixture.m_Events == Ids{ "open:" + Visible[2], "open:" + Visible[2] });
		CHECK(Navigator.CurrentDocumentId() == Visible[2]);
		CHECK(cursel(hList) == 2);
		CHECK(top_index(hList) == 0);
	}
}

TEST_CASE("일부만 보이는 행을 누른 채 1px 움직여도 이웃 행으로 넘어가지 않는다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	for (int nIndex = 0; nIndex < 4; ++nIndex) { Fixture.Seed("doc " + std::to_string(nIndex)); }
	C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
	Dialog.Open();
	C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
	const HWND hList = Navigator.ListHwnd();
	::SetFocus(hList);
	const Ids Visible = Navigator.VisibleDocumentIds();
	const LPARAM lPoint = partly_visible_point(hList, 2);
	const int nX = static_cast<short>(LOWORD(lPoint));
	const int nY = static_cast<short>(HIWORD(lPoint));

	send_message(hList, WM_LBUTTONDOWN, MK_LBUTTON, lPoint);
	CHECK(top_index(hList) == 0);
	CHECK(cursel(hList) == 2);
	for (const int nMoved : { nY + 1, nY, nY - 1 })
	{
		send_message(hList, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(nX, nMoved));
		CHECK(cursel(hList) == 2);
		CHECK(top_index(hList) == 0);
	}
	send_message(hList, WM_LBUTTONUP, 0, MAKELPARAM(nX, nY - 1));

	CHECK(cursel(hList) == 2);
	CHECK(top_index(hList) == 0);
	CHECK(Navigator.CurrentDocumentId() == Visible[2]);
}

TEST_CASE("오른쪽 누름은 목록을 밀지 않고 누른 행을 고른다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	for (int nIndex = 0; nIndex < 4; ++nIndex) { Fixture.Seed("doc " + std::to_string(nIndex)); }
	C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
	Dialog.Open();
	C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
	const HWND hList = Navigator.ListHwnd();
	::SetFocus(hList);
	const Ids Visible = Navigator.VisibleDocumentIds();

	send_message(hList, WM_RBUTTONDOWN, MK_RBUTTON, partly_visible_point(hList, 2));
	CHECK(cursel(hList) == 2);
	CHECK(top_index(hList) == 0);
	CHECK(Navigator.CurrentDocumentId() == Visible[2]);

	// 초점이 없는 밀린 목록에서는 초점을 받는 처리가 맨 위로 되돌리기 전의 행을 골라야 한다.
	select_row(Navigator, -1);
	::SetFocus(Navigator.SearchHwnd());
	send_message(hList, LB_SETTOPINDEX, 1, 0);
	REQUIRE(top_index(hList) == 1);
	send_message(hList, WM_RBUTTONDOWN, MK_RBUTTON, row_point(hList, 1));
	CHECK(cursel(hList) == 1);
	CHECK(top_index(hList) == 1);
	CHECK(Navigator.CurrentDocumentId() == Visible[1]);
}

TEST_CASE("휴지통에서 열기가 거절된 뒤의 완전 삭제와 복구는 강조된 문서를 겨눈다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	std::vector<std::string> Seeded;
	for (int nIndex = 0; nIndex < 4; ++nIndex) { Seeded.push_back(Fixture.Seed("doc " + std::to_string(nIndex))); }
	C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
	Dialog.Open();
	C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
	for (const std::string& sId : Seeded) { REQUIRE(Navigator.TrashDocument(sId).bOk); }
	Navigator.SetView(V::Trashed);
	const HWND hList = Navigator.ListHwnd();
	::SetFocus(hList);
	const Ids Visible = Navigator.VisibleDocumentIds();
	REQUIRE(Visible.size() == 4);
	Fixture.m_Events.clear();

	// 앱은 휴지통 문서의 열기를 거절하므로 창이 그대로 남는다.
	double_click(hList, partly_visible_point(hList, 2));
	REQUIRE(Dialog.IsVisible());
	CHECK(cursel(hList) == 2);
	press(Navigator, shell::IDC_NAVIGATOR_PURGE);
	CHECK(Fixture.m_Events == Ids{ "open:" + Visible[2], "open:" + Visible[2], "purge:" + Visible[2] });

	press(Navigator, shell::IDC_NAVIGATOR_RESTORE);
	CHECK_FALSE(Fixture.Load(Visible[2]).nTrashedAtUs.has_value());
	CHECK(Fixture.Load(Visible[3]).nTrashedAtUs.has_value());
}

TEST_CASE("누르고 있거나 누름이 취소돼도 명령 대상은 강조된 문서다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	Fixture.Seed("first");
	Fixture.Seed("second");
	C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
	Dialog.Open();
	C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
	const HWND hList = Navigator.ListHwnd();
	::SetFocus(hList);
	const Ids Visible = Navigator.VisibleDocumentIds();
	click(hList, row_point(hList, 0));
	REQUIRE(Navigator.CurrentDocumentId() == Visible[0]);

	// 원본은 누름에서 current 를 바꾼다.
	send_message(hList, WM_LBUTTONDOWN, MK_LBUTTON, row_point(hList, 1));
	CHECK(cursel(hList) == 1);
	CHECK(Navigator.CurrentDocumentId() == Visible[1]);
	// LISTBOX 는 누름이 취소되면 LBN_SELCHANGE 없이 LBN_SELCANCEL 만 보낸다.
	send_message(hList, WM_CANCELMODE, 0, 0);
	CHECK(cursel(hList) == 1);
	CHECK(Navigator.CurrentDocumentId() == Visible[1]);
	press(Navigator, shell::IDC_NAVIGATOR_RENAME);
	REQUIRE(Fixture.m_Inputs.size() == 1);
	CHECK(Fixture.m_Inputs.back().sInitial == L"first");
}

TEST_CASE("누른 문서가 아닌 행의 두 번 누름은 열지 않고 선택만 옮긴다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	Fixture.Seed("first");
	Fixture.Seed("second");
	C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
	Dialog.Open();
	C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
	const HWND hList = Navigator.ListHwnd();
	::SetFocus(hList);

	// QAbstractItemView 는 누른 항목과 다른 항목의 두 번 누름을 새 누름으로 다룬다.
	click(hList, row_point(hList, 0));
	send_message(hList, WM_LBUTTONDBLCLK, MK_LBUTTON, row_point(hList, 1));
	send_message(hList, WM_LBUTTONUP, 0, row_point(hList, 1));
	CHECK(Fixture.m_Events.empty());
	CHECK(cursel(hList) == 1);
	CHECK(Navigator.CurrentDocumentId() == Navigator.VisibleDocumentIds()[1]);

	// 두 누름 사이에 목록이 바뀌어 같은 자리에 다른 문서가 오면 열지 않는다.
	click(hList, row_point(hList, 0));
	const std::string sNew = Fixture.Seed("third");
	REQUIRE(Navigator.Refresh());
	REQUIRE(Navigator.VisibleDocumentIds()[0] == sNew);
	send_message(hList, WM_LBUTTONDBLCLK, MK_LBUTTON, row_point(hList, 0));
	send_message(hList, WM_LBUTTONUP, 0, row_point(hList, 0));
	CHECK(Fixture.m_Events.empty());
	CHECK(cursel(hList) == 0);
	CHECK(Navigator.CurrentDocumentId() == sNew);
}

TEST_CASE("Tab 으로 들어온 목록의 첫 이동 키는 선택 없는 current 에서 움직인다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	for (int nIndex = 0; nIndex < 5; ++nIndex) { Fixture.Seed("doc " + std::to_string(nIndex)); }
	C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
	Dialog.Open();
	C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
	const HWND hList = Navigator.ListHwnd();
	const Ids Visible = Navigator.VisibleDocumentIds();

	key(Navigator.SearchHwnd(), VK_TAB);
	key(Navigator.ViewHwnd(), VK_TAB);
	REQUIRE(::GetFocus() == hList);
	REQUIRE(cursel(hList) == LB_ERR);
	REQUIRE(Navigator.CurrentDocumentId() == Visible[0]);
	key(hList, VK_DOWN);
	CHECK(cursel(hList) == 1);
	CHECK(Navigator.CurrentDocumentId() == Visible[1]);

	const auto again = [&]()
	{
		select_row(Navigator, -1);
		::SetFocus(Navigator.SearchHwnd());
		::SetFocus(hList);
		REQUIRE(cursel(hList) == LB_ERR);
		REQUIRE(Navigator.CurrentDocumentId() == Visible[0]);
	};
	// 원본은 current 가 움직이지 않는 키로는 선택을 만들지 않는다.
	for (const UINT nKey : { VK_UP, VK_HOME, VK_PRIOR })
	{
		CAPTURE(nKey);
		again();
		key(hList, nKey);
		CHECK(cursel(hList) == LB_ERR);
		CHECK(Navigator.CurrentDocumentId() == Visible[0]);
	}
	again();
	key(hList, VK_END);
	CHECK(cursel(hList) == 4);
	CHECK(Navigator.CurrentDocumentId() == Visible[4]);
}

TEST_CASE("조합 키가 눌린 Enter 는 기본 단추를 누르지 않고 Ctrl+Tab 은 초점을 옮기지 않는다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	const std::string sId = Fixture.Seed("only");
	C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
	Dialog.Open();
	C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
	const HWND hList = Navigator.ListHwnd();

	for (const int nModifier : { VK_SHIFT, VK_CONTROL })
	{
		CAPTURE(nModifier);
		for (const HWND hFrom : { Navigator.SearchHwnd(), Navigator.ViewHwnd(), hList })
		{
			Fixture.m_Events.clear();
			Fixture.m_Inputs.clear();
			::SetFocus(hFrom);
			const C_HELD_KEY Held(nModifier);
			key(hFrom, VK_RETURN);
			CHECK(Fixture.m_Inputs.empty());
			// 목록의 활성화는 원본도 조합 키와 무관하다.
			CHECK(Fixture.m_Events == (hFrom == hList ? Ids{ "open:" + sId } : Ids{}));
		}
		// 초점이 있는 단추의 Enter 는 조합 키가 있어도 그 단추를 누른다.
		const HWND hRename = Navigator.ControlHwnd(shell::IDC_NAVIGATOR_RENAME);
		::SetFocus(hRename);
		Fixture.m_Inputs.clear();
		const C_HELD_KEY Held(nModifier);
		key(hRename, VK_RETURN);
		CHECK(Fixture.m_Inputs.size() == 1);
	}

	::SetFocus(Navigator.SearchHwnd());
	const C_HELD_KEY Held(VK_CONTROL);
	key(Navigator.SearchHwnd(), VK_TAB);
	CHECK(::GetFocus() == Navigator.SearchHwnd());
}

TEST_CASE("문서 목록 창은 소유 창의 모니터에서 만들고 그 창의 DPI 로 크기를 잡는다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	// 주 모니터가 아닌 모니터가 있으면 소유 창을 그리로 옮긴다.
	RECT Secondary{};
	const auto find_secondary = [](HMONITOR _hMonitor, HDC, LPRECT, LPARAM _lParam) -> BOOL
	{
		MONITORINFO Info{ sizeof(Info) };
		if (::GetMonitorInfoW(_hMonitor, &Info) && (Info.dwFlags & MONITORINFOF_PRIMARY) == 0)
		{
			*reinterpret_cast<RECT*>(_lParam) = Info.rcWork;
			return(FALSE);
		}
		return(TRUE);
	};
	::EnumDisplayMonitors(nullptr, nullptr, +find_secondary, reinterpret_cast<LPARAM>(&Secondary));
	if (::IsRectEmpty(&Secondary))
	{
		WARN("모니터가 하나뿐이라 다른 모니터 배치는 확인하지 못한다.");
	}
	else
	{
		REQUIRE(::SetWindowPos(Fixture.Host(), nullptr, Secondary.left + 40, Secondary.top + 40, 0, 0,
			SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE);
	}

	C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
	CHECK(::MonitorFromWindow(Dialog.Hwnd(), MONITOR_DEFAULTTONEAREST) ==
		::MonitorFromWindow(Fixture.Host(), MONITOR_DEFAULTTONEAREST));
	RECT Client{};
	::GetClientRect(Dialog.Hwnd(), &Client);
	const int nDpi = static_cast<int>(::GetDpiForWindow(Dialog.Hwnd()));
	CHECK(Client.right == ::MulDiv(314, nDpi, 96));
	CHECK(Client.bottom == ::MulDiv(359, nDpi, 96));
}

TEST_CASE("제품용 문서 대화상자는 소유 창 가운데에 뜨고 작업 영역을 벗어나지 않는다", "[w7-document-navigator]")
{
	pynote::harness::TestWindow Owner(pynote::harness::TestWindowOptions{ L"W7 prompt center", 400, 300, true });
	const shell::S_DOCUMENT_PROMPTS Prompts = shell::MakeWin32DocumentPrompts(::GetModuleHandleW(nullptr));
	const RECT Work = work_area_of(Owner.hwnd());

	RECT Dialog{};
	const auto capture = [&Dialog]()
	{
		Dialog = RECT{};
		on_dialog([&Dialog](HWND _hDialog)
		{
			::GetWindowRect(_hDialog, &Dialog);
			::SendMessageW(_hDialog, WM_CLOSE, 0, 0);
		});
	};
	const std::vector<std::pair<const char*, std::function<void()>>> Kinds{
		{ "confirm", [&]() { Prompts.ConfirmDefaultNo(Owner.hwnd(), L"t", L"x"); } },
		{ "input", [&]() { Prompts.InputText(Owner.hwnd(), L"t", L"l", L""); } },
		{ "message", [&]() { Prompts.Message(Owner.hwnd(), shell::E_DOCUMENT_MESSAGE::Critical, L"t", L"x"); } },
	};
	const auto place = [&Owner](LONG _nLeft, LONG _nTop)
	{
		REQUIRE(::SetWindowPos(Owner.hwnd(), nullptr, _nLeft, _nTop, 0, 0,
			SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE);
	};
	for (const auto& [pszKind, Open] : Kinds)
	{
		CAPTURE(pszKind);
		place(Work.left + 200, Work.top + 150);
		RECT Base{};
		::GetWindowRect(Owner.hwnd(), &Base);
		capture();
		Open();
		REQUIRE(Dialog.right > Dialog.left);
		CHECK(std::abs((Dialog.left + Dialog.right) - (Base.left + Base.right)) <= 2);
		CHECK(std::abs((Dialog.top + Dialog.bottom) - (Base.top + Base.bottom)) <= 2);

		place(Work.right - 40, Work.bottom - 40);
		capture();
		Open();
		REQUIRE(Dialog.right > Dialog.left);
		CHECK(Dialog.right <= Work.right);
		CHECK(Dialog.bottom <= Work.bottom);
		CHECK(Dialog.left >= Work.left);
		CHECK(Dialog.top >= Work.top);
	}
}

namespace
{
	// 마지막 행 아래의 빈 곳이다.
	LPARAM blank_point(HWND _hList)
	{
		const LRESULT nCount = send_message(_hList, LB_GETCOUNT, 0, 0);
		REQUIRE(nCount > 0);
		RECT Last{};
		REQUIRE(send_message(_hList, LB_GETITEMRECT, static_cast<WPARAM>(nCount - 1),
			reinterpret_cast<LPARAM>(&Last)) != LB_ERR);
		RECT Client{};
		::GetClientRect(_hList, &Client);
		REQUIRE(Last.bottom + 4 < Client.bottom);
		return(MAKELPARAM(8, Last.bottom + 3));
	}

	// 단추 메시지는 누름, 뗌, 두 번 누름 순서로 번호가 이어진다.
	void click_with(HWND _hList, UINT _nDown, LPARAM _lPoint)
	{
		send_message(_hList, _nDown, 0, _lPoint);
		send_message(_hList, _nDown + 1, 0, _lPoint);
	}

	void double_click_with(HWND _hList, UINT _nDown, LPARAM _lPoint)
	{
		click_with(_hList, _nDown, _lPoint);
		send_message(_hList, _nDown + 2, 0, _lPoint);
		send_message(_hList, _nDown + 1, 0, _lPoint);
	}

	// 대상이 없으면 어떤 문서 명령도 일어나지 않아야 한다. 완전 삭제를 가장 먼저 누른다.
	void require_no_target(C_FIXTURE& _Fixture, C_DOCUMENT_LIST_DIALOG& _Dialog)
	{
		C_DOCUMENT_NAVIGATOR& Navigator = _Dialog.Navigator();
		const std::string sBefore = _Fixture.Dump();
		_Fixture.m_Events.clear();
		_Fixture.m_Inputs.clear();
		CHECK_FALSE(Navigator.CurrentDocumentId().has_value());
		CHECK(cursel(Navigator.ListHwnd()) == LB_ERR);
		for (const UINT nId : { shell::IDC_NAVIGATOR_PURGE, shell::IDC_NAVIGATOR_TRASH,
			shell::IDC_NAVIGATOR_ARCHIVE, shell::IDC_NAVIGATOR_RESTORE, shell::IDC_NAVIGATOR_RENAME })
		{
			press(Navigator, nId);
		}
		_Dialog.RequestOpenInNewWindow();
		CHECK_FALSE(Navigator.ActivateCurrent());
		CHECK(_Fixture.m_Events.empty());
		CHECK(_Fixture.m_Inputs.empty());
		CHECK(_Fixture.Dump() == sBefore);
	}
}

TEST_CASE("강조가 없을 때 빈 곳을 누르면 명령 대상이 생기지 않는다", "[w7-document-navigator]")
{
	for (const V eView : { V::Active, V::Trashed })
	{
		for (const UINT nDown : { WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN })
		{
			CAPTURE(static_cast<int>(eView), nDown);
			C_FIXTURE Fixture;
			const std::string sId = Fixture.Seed("only");
			C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
			Dialog.Open();
			C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
			if (eView == V::Trashed) { REQUIRE(Navigator.TrashDocument(sId).bOk); }
			Navigator.SetView(eView);
			const HWND hList = Navigator.ListHwnd();
			::SetFocus(Navigator.SearchHwnd());
			REQUIRE_FALSE(Navigator.CurrentDocumentId().has_value());

			click_with(hList, nDown, blank_point(hList));

			CHECK(::GetFocus() == hList);
			require_no_target(Fixture, Dialog);
			// 누름이 아닌 두 번 누름의 둘째 누름도 같다.
			::SetFocus(Navigator.SearchHwnd());
			send_message(hList, nDown + 2, 0, blank_point(hList));
			send_message(hList, nDown + 1, 0, blank_point(hList));
			require_no_target(Fixture, Dialog);
		}
	}
}

TEST_CASE("창을 다시 활성화하는 빈 곳 누름은 두 처리 순서 모두 원본과 같은 대상을 남긴다", "[w7-document-navigator]")
{
	for (const UINT nDown : { WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN })
	{
		for (const bool bListRemembered : { false, true })
		{
			for (const bool bFocusFirst : { false, true })
			{
				CAPTURE(nDown, bListRemembered, bFocusFirst);
				C_FIXTURE Fixture;
				const std::string sId = Fixture.Seed("only");
				C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
				Dialog.Open();
				C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
				REQUIRE(Navigator.TrashDocument(sId).bOk);
				Navigator.SetView(V::Trashed);
				const HWND hList = Navigator.ListHwnd();
				::SetFocus(Navigator.SearchHwnd());
				if (bListRemembered) { click_with(hList, WM_LBUTTONDOWN, blank_point(hList)); }
				REQUIRE_FALSE(Navigator.CurrentDocumentId().has_value());
				::SetFocus(nullptr);

				// 대화상자의 WM_SETFOCUS 가 기억한 자식에 초점을 되돌린다.
				if (bFocusFirst) { send_message(Dialog.Hwnd(), WM_SETFOCUS, 0, 0); }
				click_with(hList, nDown, blank_point(hList));
				if (!bFocusFirst) { send_message(Dialog.Hwnd(), WM_SETFOCUS, 0, 0); }

				REQUIRE(::GetFocus() == hList);
				if (bListRemembered && bFocusFirst)
				{
					// 원본도 목록이 활성화로 초점을 되받으면 첫 행이 current 이고 빈 곳 누름이 지우지 않는다
					// (probes/par2_navifix2_qt.py 의 C).
					CHECK(Navigator.CurrentDocumentId() == sId);
					CHECK(cursel(hList) == LB_ERR);
				}
				else { require_no_target(Fixture, Dialog); }
			}
		}
	}
}

TEST_CASE("Tab 으로 잡은 current 는 빈 곳 누름 뒤에도 원본처럼 남는다", "[w7-document-navigator]")
{
	for (const UINT nDown : { WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN })
	{
		CAPTURE(nDown);
		C_FIXTURE Fixture;
		const std::string sId = Fixture.Seed("only");
		C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
		Dialog.Open();
		C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
		const HWND hList = Navigator.ListHwnd();
		::SetFocus(Navigator.ViewHwnd());
		key(Navigator.ViewHwnd(), VK_TAB);
		REQUIRE(::GetFocus() == hList);

		click_with(hList, nDown, blank_point(hList));

		CHECK(Navigator.CurrentDocumentId() == sId);
		CHECK(cursel(hList) == LB_ERR);
	}
}

TEST_CASE("Tab 으로 초점을 받아도 스크롤한 목록의 맨 위 행은 그대로다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	for (int nIndex = 0; nIndex < 8; ++nIndex) { Fixture.Seed("doc " + std::to_string(nIndex)); }
	C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
	Dialog.Open();
	C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
	const HWND hList = Navigator.ListHwnd();
	const Ids Visible = Navigator.VisibleDocumentIds();
	::SetFocus(Navigator.ViewHwnd());
	send_message(hList, LB_SETTOPINDEX, 3, 0);
	REQUIRE(top_index(hList) == 3);

	key(Navigator.ViewHwnd(), VK_TAB);

	REQUIRE(::GetFocus() == hList);
	CHECK(top_index(hList) == 3);
	CHECK(cursel(hList) == LB_ERR);
	CHECK(Navigator.CurrentDocumentId() == Visible[0]);
}

TEST_CASE("좌우 키는 선택을 다른 문서로 옮기지 않는다", "[w7-document-navigator]")
{
	for (const bool bWide : { false, true })
	{
		CAPTURE(bWide);
		C_FIXTURE Fixture;
		for (int nIndex = 0; nIndex < 3; ++nIndex)
		{
			Fixture.Seed(bWide ? std::string(160, 'W') : "doc " + std::to_string(nIndex));
		}
		C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
		Dialog.Open();
		C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
		const HWND hList = Navigator.ListHwnd();
		const Ids Visible = Navigator.VisibleDocumentIds();
		RECT Client{};
		::GetClientRect(hList, &Client);
		REQUIRE((send_message(hList, LB_GETHORIZONTALEXTENT, 0, 0) > Client.right) == bWide);
		::SetFocus(Navigator.ViewHwnd());
		key(Navigator.ViewHwnd(), VK_TAB);
		REQUIRE(::GetFocus() == hList);

		// 선택 없는 current 에서는 선택이 생기지 않는다.
		for (const UINT nKey : { VK_RIGHT, VK_LEFT, VK_LEFT })
		{
			key(hList, nKey);
			CHECK(cursel(hList) == LB_ERR);
			CHECK(Navigator.CurrentDocumentId() == Visible[0]);
		}

		// 넘치는 목록에서도 원본은 선택도 가로 위치도 옮기지 않는다(probes/par2_navifix2_qt.py 의 M).
		select_row(Navigator, 1);
		for (const UINT nKey : { VK_RIGHT, VK_RIGHT, VK_LEFT, VK_LEFT, VK_LEFT })
		{
			key(hList, nKey);
			CHECK(cursel(hList) == 1);
			CHECK(::GetScrollPos(hList, SB_HORZ) == 0);
		}
		CHECK(Navigator.CurrentDocumentId() == Visible[1]);
	}
}

TEST_CASE("조합 키가 눌린 Escape 는 문서 목록 창을 닫지 않는다", "[w7-document-navigator]")
{
	C_FIXTURE Fixture;
	Fixture.Seed("only");
	C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
	Dialog.Open();
	C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
	const std::vector<HWND> Targets{ Navigator.SearchHwnd(), Navigator.ViewHwnd(), Navigator.ListHwnd(),
		Navigator.ControlHwnd(shell::IDC_NAVIGATOR_NEW), Dialog.OpenNewHwnd() };
	const std::vector<std::vector<int>> Chords{ { VK_SHIFT }, { VK_CONTROL }, { VK_MENU }, { VK_CONTROL, VK_SHIFT } };
	for (const std::vector<int>& Chord : Chords)
	{
		for (const HWND hTarget : Targets)
		{
			CAPTURE(Chord, hTarget);
			::SetFocus(hTarget);
			{
				std::deque<C_HELD_KEY> Held;
				for (const int nKey : Chord) { Held.emplace_back(nKey); }
				key(hTarget, VK_ESCAPE);
				CHECK(Dialog.IsVisible());
			}
			// 뒤에 만든 것이 먼저 풀리지 않아도 다음 조합이 섞이지 않게 비운다.
			BYTE State[256]{};
			REQUIRE(::GetKeyboardState(State) != FALSE);
			State[VK_SHIFT] = State[VK_CONTROL] = State[VK_MENU] = 0;
			REQUIRE(::SetKeyboardState(State) != FALSE);
			if (!Dialog.IsVisible()) { Dialog.Open(); }
		}
	}
	for (const HWND hTarget : Targets)
	{
		CAPTURE(hTarget);
		Dialog.Open();
		::SetFocus(hTarget);
		key(hTarget, VK_ESCAPE);
		CHECK_FALSE(Dialog.IsVisible());
	}
}

TEST_CASE("오른쪽과 가운데 단추는 행을 고르고 두 번 누름은 한 번만 연다", "[w7-document-navigator]")
{
	for (const UINT nDown : { WM_RBUTTONDOWN, WM_MBUTTONDOWN })
	{
		CAPTURE(nDown);
		C_FIXTURE Fixture;
		for (int nIndex = 0; nIndex < 4; ++nIndex) { Fixture.Seed("doc " + std::to_string(nIndex)); }
		C_DOCUMENT_LIST_DIALOG& Dialog = Fixture.OpenDialog();
		Dialog.Open();
		C_DOCUMENT_NAVIGATOR& Navigator = Dialog.Navigator();
		const HWND hList = Navigator.ListHwnd();
		const Ids Visible = Navigator.VisibleDocumentIds();
		::SetFocus(Navigator.SearchHwnd());

		// 한 번 누름은 고르기만 하고 일부만 보이는 행도 목록을 밀지 않는다.
		click_with(hList, nDown, partly_visible_point(hList, 2));
		CHECK(::GetFocus() == hList);
		CHECK(cursel(hList) == 2);
		CHECK(top_index(hList) == 0);
		CHECK(Navigator.CurrentDocumentId() == Visible[2]);
		CHECK(Fixture.m_Events.empty());

		double_click_with(hList, nDown, row_point(hList, 1));
		CHECK(Fixture.m_Events == Ids{ "open:" + Visible[1] });
		CHECK(Navigator.CurrentDocumentId() == Visible[1]);

		// 누른 문서가 아닌 행의 두 번 누름은 새 누름이다.
		Fixture.m_Events.clear();
		click_with(hList, nDown, row_point(hList, 0));
		send_message(hList, nDown + 2, 0, row_point(hList, 1));
		send_message(hList, nDown + 1, 0, row_point(hList, 1));
		CHECK(Fixture.m_Events.empty());
		CHECK(cursel(hList) == 1);
		CHECK(Navigator.CurrentDocumentId() == Visible[1]);
	}
}
