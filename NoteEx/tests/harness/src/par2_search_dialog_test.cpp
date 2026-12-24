#include <catch_amalgamated.hpp>

#include "pynote/harness/win32_harness.h"

// windows.h 의 CreateEvent 매크로가 repositories.h 의 멤버 이름을 바꾸기 전에 걷는다 - 다른 TU 와 같은 순서 계약.
#ifdef CreateEvent
#undef CreateEvent
#endif

#include "CSearchDialog.h"

#include "pynote/core/application/search_result_plan.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/migration_runner.h"
#include "pynote/core/storage/repositories.h"

#include <commctrl.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#pragma comment(lib, "NoteExCore")

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace shell = pynote::shell;
	namespace storage = pynote::core::storage;
	using pynote::harness::TestWindow;

	std::atomic<unsigned long> g_nSequence{ 0 };

	std::string u8s(const char8_t* _pszText) { return(reinterpret_cast<const char*>(_pszText)); }

	std::wstring window_text(HWND _hWnd)
	{
		std::wstring Text(static_cast<std::size_t>(::GetWindowTextLengthW(_hWnd)) + 1, L'\0');
		Text.resize(static_cast<std::size_t>(::GetWindowTextW(_hWnd, Text.data(), static_cast<int>(Text.size()))));
		return(Text);
	}

	class C_SEARCH_FIXTURE
	{
	public:
		C_SEARCH_FIXTURE()
			: m_Path(std::filesystem::temp_directory_path() / (L"NoteEx-par2-search-" +
				std::to_wstring(::GetCurrentProcessId()) + L"_" + std::to_wstring(::GetTickCount64()) + L"_" +
				std::to_wstring(++g_nSequence) + L".db")),
			  m_Repositories(m_Database),
			  m_Parent(pynote::harness::TestWindowOptions{ L"par2 search owner", 900, 700, true })
		{
			REQUIRE(m_Database.Open(m_Path.string()));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, m_Path.string());
			REQUIRE(Runner.Run(m_Database) == storage::E_MIGRATE_RESULT::Ok);
			REQUIRE(Dialog.Initialize(::GetModuleHandleW(nullptr)));
			this->Bind(std::make_shared<app::C_SEARCH_RESULT_PLANNER>(m_Repositories));
		}

		~C_SEARCH_FIXTURE()
		{
			Dialog.Destroy();
			m_Database.Close();
			std::error_code Error;
			std::filesystem::remove(m_Path, Error);
			std::filesystem::remove(m_Path.string() + "-wal", Error);
			std::filesystem::remove(m_Path.string() + "-shm", Error);
		}

		void Bind(std::shared_ptr<const app::C_SEARCH_RESULT_PLANNER> _Planner)
		{
			shell::S_SEARCH_DIALOG_PORTS Ports;
			Ports.Planner = std::move(_Planner);
			Ports.Activate = [this](const std::string& _sDocumentId, const std::optional<std::string>& _sCardId) {
				// 원본처럼 결과를 여는 쪽은 창이 이미 숨은 뒤에 불린다.
				HiddenAtActivation = !Dialog.IsVisible();
				Activations.emplace_back(_sDocumentId, _sCardId);
			};
			Ports.ReportError = [this](const std::string& _sMessage) { Errors.push_back(_sMessage); };
			Ports.ReadComposition = [this](HWND) { return(Composition); };
			Dialog.SetPorts(std::move(Ports));
		}

		// 질의를 기록하는 계획기. 저장소 결과는 비어 있다.
		void BindRecorder()
		{
			this->Bind(std::make_shared<app::C_SEARCH_RESULT_PLANNER>(
				[this](const std::string& _sQuery, std::vector<domain::S_DOCUMENT>*) {
					Queries.push_back(_sQuery);
					return(DocumentResult);
				},
				[](const std::string&, std::vector<domain::S_CARD>*) { return(storage::E_REPO_RESULT::Ok); },
				[](const std::string&, domain::S_DOCUMENT*) { return(storage::E_REPO_RESULT::NotFound); }));
		}

		void Document(const std::string& _sId, const std::string& _sTitle, std::int64_t _nUpdatedAtUs = 1000)
		{
			domain::S_DOCUMENT Document;
			Document.sId = _sId;
			Document.sTitle = _sTitle;
			Document.nCreatedAtUs = 1000;
			Document.nUpdatedAtUs = _nUpdatedAtUs;
			REQUIRE(m_Repositories.CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
			domain::S_CAPTURE_OPERATION Operation;
			Operation.sId = _sId + "-operation";
			Operation.sDocumentId = _sId;
			Operation.nCreatedAtUs = 1000;
			REQUIRE(m_Repositories.CreateCaptureOperation(Operation) == storage::E_REPO_RESULT::Ok);
		}

		void Card(const std::string& _sDocumentId, const std::string& _sId, const std::string& _sBody,
			std::int64_t _nPosition)
		{
			domain::S_CARD Card;
			Card.sId = _sId;
			Card.sDocumentId = _sDocumentId;
			Card.sOperationId = _sDocumentId + "-operation";
			Card.nPositionKey = _nPosition;
			// capture_seq 는 전체에서 유일해야 한다.
			Card.nCaptureSeq = ++m_nCaptureSeq;
			Card.nCreatedAtUs = 1000;
			Card.nUpdatedAtUs = 1000;
			Card.eSource = domain::E_CARD_SOURCE::Typing;
			Card.sBody = _sBody;
			REQUIRE(m_Repositories.CreateCard(Card) == storage::E_REPO_RESULT::Ok);
		}

		// 카드를 넣은 뒤에 버린다 - 버린 문서에는 카드를 넣을 수 없다.
		void Trash(const std::string& _sDocumentId)
		{
			domain::S_DOCUMENT Document;
			REQUIRE(m_Repositories.GetDocument(_sDocumentId, &Document) == storage::E_REPO_RESULT::Ok);
			Document.nTrashedAtUs = 3000;
			REQUIRE(m_Repositories.UpdateDocument(Document) == storage::E_REPO_RESULT::Ok);
		}

		int Rows() const
		{
			return(static_cast<int>(::SendMessageW(Dialog.ResultsHwnd(), LVM_GETITEMCOUNT, 0, 0)));
		}

		std::wstring Cell(int _nRow, int _nColumn) const
		{
			std::vector<wchar_t> Buffer(1024);
			LVITEMW Item{};
			Item.iSubItem = _nColumn;
			Item.pszText = Buffer.data();
			Item.cchTextMax = static_cast<int>(Buffer.size());
			::SendMessageW(Dialog.ResultsHwnd(), LVM_GETITEMTEXTW, static_cast<WPARAM>(_nRow),
				reinterpret_cast<LPARAM>(&Item));
			return(Item.pszText);
		}

		int Column(int _nColumn) const
		{
			return(static_cast<int>(::SendMessageW(Dialog.ResultsHwnd(), LVM_GETCOLUMNWIDTH,
				static_cast<WPARAM>(_nColumn), 0)));
		}

		std::wstring Label() const { return(window_text(Dialog.LabelHwnd())); }

		void Type(const wchar_t* _pszText)
		{
			for (const wchar_t* pch = _pszText; *pch; ++pch)
			{
				::SendMessageW(Dialog.QueryHwnd(), WM_CHAR, *pch, 1);
			}
		}

		void Key(HWND _hWnd, WPARAM _nKey) { ::SendMessageW(_hWnd, WM_KEYDOWN, _nKey, 1); }

		void Show() { Dialog.Show(m_Parent.hwnd()); }
		HWND Owner() const { return(m_Parent.hwnd()); }

		C_SEARCH_DIALOG Dialog;
		std::vector<std::pair<std::string, std::optional<std::string>>> Activations;
		std::vector<std::string> Errors;
		std::vector<std::string> Queries;
		std::wstring Composition;
		storage::E_REPO_RESULT DocumentResult{ storage::E_REPO_RESULT::Ok };
		bool HiddenAtActivation{ false };

	private:
		std::filesystem::path m_Path;
		storage::C_DATABASE m_Database;
		storage::C_REPOSITORIES m_Repositories;
		TestWindow m_Parent;
		std::int64_t m_nCaptureSeq{ 0 };
	};
}

TEST_CASE("PLAN-W7-0052 search result opens card in document owner window (dialog half)",
	"[par2-search][PLAN-W7-0052]")
{
	C_SEARCH_FIXTURE Fixture;
	Fixture.Document("search-owned", u8s(u8"검색 소유 문서"));
	Fixture.Document("search-requesting", u8s(u8"검색 요청 문서"));
	Fixture.Card("search-owned", "dirty-card", u8s(u8"검색 전에 편집할 카드"), 1024);
	Fixture.Card("search-owned", "result-card", u8s(u8"소유 창에서만 열릴 검색 결과"), 2048);
	Fixture.Show();

	Fixture.Dialog.Search(L"소유 창에서만");
	REQUIRE(Fixture.Rows() == 1);
	CHECK(Fixture.Cell(0, 0) == L"카드 본문");
	CHECK(Fixture.Cell(0, 1) == L"검색 소유 문서");
	CHECK(Fixture.Cell(0, 2) == L"소유 창에서만 열릴 검색 결과");
	Fixture.Dialog.ActivateRow(0);

	REQUIRE(Fixture.Activations.size() == 1);
	CHECK(Fixture.Activations[0].first == "search-owned");
	CHECK(Fixture.Activations[0].second == std::optional<std::string>("result-card"));
	CHECK(Fixture.HiddenAtActivation);
	CHECK_FALSE(Fixture.Dialog.IsVisible());
}

TEST_CASE("PLAN-W5-0049 search result activation hides dialog (dialog half)",
	"[par2-search][PLAN-W5-0049]")
{
	C_SEARCH_FIXTURE Fixture;
	Fixture.Document("document", u8s(u8"문서"));
	Fixture.Card("document", "card", u8s(u8"검색할 본문"), 1024);
	Fixture.Show();
	Fixture.Type(L"검색할");
	REQUIRE(Fixture.Rows() == 1);

	// 빈 곳 두 번 누르기는 항목이 없어 아무 일도 없다.
	NMITEMACTIVATE Click{};
	Click.hdr.hwndFrom = Fixture.Dialog.ResultsHwnd();
	Click.hdr.code = NM_DBLCLK;
	Click.iItem = -1;
	::SendMessageW(Fixture.Dialog.Hwnd(), WM_NOTIFY, 0, reinterpret_cast<LPARAM>(&Click));
	CHECK(Fixture.Activations.empty());
	CHECK(Fixture.Dialog.IsVisible());

	Click.iItem = 0;
	::SendMessageW(Fixture.Dialog.Hwnd(), WM_NOTIFY, 0, reinterpret_cast<LPARAM>(&Click));
	REQUIRE(Fixture.Activations.size() == 1);
	CHECK(Fixture.Activations[0].second == std::optional<std::string>("card"));
	CHECK(Fixture.HiddenAtActivation);
	CHECK_FALSE(Fixture.Dialog.IsVisible());
	Fixture.Dialog.ActivateRow(5);
	CHECK(Fixture.Activations.size() == 1);
}

namespace
{
	// 이 스레드의 키 상태표만 바꾼다(실제 입력은 만들지 않는다). 소멸하면 앞 상태로 되돌린다.
	class C_HELD_KEYS
	{
	public:
		explicit C_HELD_KEYS(const std::vector<int>& _Keys)
		{
			REQUIRE(::GetKeyboardState(m_Saved));
			BYTE State[256];
			::memcpy(State, m_Saved, sizeof(State));
			for (const int nKey : _Keys) { State[nKey] |= 0x80; }
			REQUIRE(::SetKeyboardState(State));
		}
		~C_HELD_KEYS() { ::SetKeyboardState(m_Saved); }

	private:
		BYTE m_Saved[256]{};
	};
}

TEST_CASE("PAR2-SEARCH escape with a modifier key leaves the window open", "[par2-search]")
{
	C_SEARCH_FIXTURE Fixture;
	Fixture.Show();
	const HWND hQuery = Fixture.Dialog.QueryHwnd();
	const HWND hResults = Fixture.Dialog.ResultsHwnd();
	for (const auto& Keys : { std::vector<int>{ VK_SHIFT }, std::vector<int>{ VK_CONTROL },
		std::vector<int>{ VK_MENU }, std::vector<int>{ VK_CONTROL, VK_SHIFT } })
	{
		const C_HELD_KEYS Held(Keys);
		Fixture.Key(hQuery, VK_ESCAPE);
		CHECK(Fixture.Dialog.IsVisible());
		Fixture.Key(hResults, VK_ESCAPE);
		CHECK(Fixture.Dialog.IsVisible());
	}
	Fixture.Key(hQuery, VK_ESCAPE);
	CHECK_FALSE(Fixture.Dialog.IsVisible());
}

TEST_CASE("PAR2-SEARCH result columns are measured again after a DPI change", "[par2-search]")
{
	C_SEARCH_FIXTURE Fixture;
	Fixture.Document("document", u8s(u8"배율이 바뀌면 다시 재야 하는 제법 긴 문서 제목"));
	Fixture.Show();
	const HWND hDialog = Fixture.Dialog.Hwnd();
	const UINT nDpi = ::GetDpiForWindow(hDialog) * 2;
	const auto change_dpi = [hDialog, nDpi]() {
		RECT Window{};
		::GetWindowRect(hDialog, &Window);
		::SendMessageW(hDialog, WM_DPICHANGED, MAKEWPARAM(nDpi, nDpi), reinterpret_cast<LPARAM>(&Window));
	};

	SECTION("검색 전에는 처음 폭을 새 배율로 옮긴다")
	{
		change_dpi();
		CHECK(Fixture.Column(0) == ::MulDiv(100, static_cast<int>(nDpi), 96));
		CHECK(Fixture.Column(1) == ::MulDiv(100, static_cast<int>(nDpi), 96));
	}
	SECTION("검색 뒤에는 내용 폭을 새 글꼴로 잰다")
	{
		Fixture.Dialog.Search(L"배율이");
		REQUIRE(Fixture.Rows() == 1);
		const int nKind = Fixture.Column(0);
		const int nTitle = Fixture.Column(1);
		change_dpi();
		CHECK(Fixture.Column(0) > nKind);
		CHECK(Fixture.Column(1) > nTitle);
	}
}

TEST_CASE("PAR2-SEARCH every keystroke searches and the label and rows follow the original",
	"[par2-search][WTL-CAP-FI-053][WTL-CAP-FI-054]")
{
	C_SEARCH_FIXTURE Fixture;
	Fixture.Document("older", u8s(u8"바늘 문서"), 1000);
	Fixture.Document("newer", u8s(u8"다른 문서"), 2000);
	Fixture.Document("trashed", u8s(u8"버린 바늘"), 3000);
	std::string sLong;
	for (int i = 0; i < 200; ++i) { sLong += u8s(u8"가"); }
	Fixture.Card("newer", "n1", u8s(u8"첫 줄\n바늘 둘째 줄"), 1024);
	Fixture.Card("older", "o1", u8s(u8"바늘 ") + sLong, 1024);
	Fixture.Card("trashed", "t1", u8s(u8"바늘"), 1024);
	Fixture.Trash("trashed");
	Fixture.Card("newer", "n2", u8s(u8"할인 50% 행사"), 2048);
	std::string sPictures = u8s(u8"그림 ");
	for (int i = 0; i < 200; ++i) { sPictures += u8s(u8"😀"); }
	Fixture.Card("newer", "n3", sPictures, 3072);
	Fixture.Show();

	CHECK(Fixture.Label() == L"검색어를 입력하세요.");
	CHECK(Fixture.Rows() == 0);
	CHECK(::IsWindowVisible(Fixture.Dialog.PlaceholderHwnd()));
	CHECK(window_text(Fixture.Dialog.PlaceholderHwnd()) == L"문서 제목 또는 카드 본문 검색");
	CHECK_FALSE(::IsWindowVisible(Fixture.Dialog.ClearHwnd()));

	Fixture.Type(L"바늘");
	CHECK_FALSE(::IsWindowVisible(Fixture.Dialog.PlaceholderHwnd()));
	CHECK(::IsWindowVisible(Fixture.Dialog.ClearHwnd()));
	REQUIRE(Fixture.Rows() == 3);
	CHECK(Fixture.Label() == L"3개 결과");
	// 제목 행이 먼저이고, 제목에 검색어가 없는 문서는 제목 행이 없다. 휴지통 문서는 없다.
	CHECK(Fixture.Cell(0, 0) == L"문서 제목");
	CHECK(Fixture.Cell(0, 1) == L"바늘 문서");
	CHECK(Fixture.Cell(0, 2) == L"바늘 문서");
	CHECK(Fixture.Cell(1, 0) == L"카드 본문");
	CHECK(Fixture.Cell(1, 1) == L"다른 문서");
	CHECK(Fixture.Cell(1, 2) == L"첫 줄 바늘 둘째 줄");
	CHECK(Fixture.Cell(2, 1) == L"바늘 문서");
	CHECK(Fixture.Cell(2, 2).size() == 158);
	CHECK(Fixture.Cell(2, 2).back() == L'…');

	// 마지막 열은 남은 폭까지 늘리되 내용이 더 넓으면 내용 폭이다.
	RECT Client{};
	::GetClientRect(Fixture.Dialog.ResultsHwnd(), &Client);
	CHECK(Fixture.Column(0) + Fixture.Column(1) + Fixture.Column(2) > Client.right);

	// 지우기 단추는 본문을 비우고 안내 상태로 돌린다.
	::SendMessageW(Fixture.Dialog.ClearHwnd(), BM_CLICK, 0, 0);
	CHECK(window_text(Fixture.Dialog.QueryHwnd()).empty());
	CHECK(Fixture.Rows() == 0);
	CHECK(Fixture.Label() == L"검색어를 입력하세요.");
	CHECK(::GetFocus() == Fixture.Dialog.QueryHwnd());

	// 공백뿐인 질의는 빈 질의다.
	Fixture.Type(L"   ");
	CHECK(Fixture.Label() == L"검색어를 입력하세요.");
	CHECK(Fixture.Rows() == 0);

	::SetWindowTextW(Fixture.Dialog.QueryHwnd(), L"없는말");
	CHECK(Fixture.Label() == L"0개 결과");
	::SetWindowTextW(Fixture.Dialog.QueryHwnd(), L"다른");
	REQUIRE(Fixture.Rows() == 1);
	::GetClientRect(Fixture.Dialog.ResultsHwnd(), &Client);
	CHECK(Fixture.Column(0) + Fixture.Column(1) + Fixture.Column(2) == Client.right);

	// '%' 와 '_' 는 LIKE 와일드카드가 아니라 글자 그대로다.
	::SetWindowTextW(Fixture.Dialog.QueryHwnd(), L"%");
	REQUIRE(Fixture.Rows() == 1);
	CHECK(Fixture.Cell(0, 2) == L"할인 50% 행사");
	::SetWindowTextW(Fixture.Dialog.QueryHwnd(), L"_");
	CHECK(Fixture.Rows() == 0);

	// 160 자를 넘는 본문은 코드 포인트로 157 자를 남긴다 - 앞 3자와 그림 154개(UTF-16 두 단위), 말줄임표.
	::SetWindowTextW(Fixture.Dialog.QueryHwnd(), L"그림");
	REQUIRE(Fixture.Rows() == 1);
	CHECK(Fixture.Cell(0, 2).size() == 3 + 154 * 2 + 1);
	CHECK(Fixture.Cell(0, 2).back() == L'…');
}

TEST_CASE("PAR2-SEARCH keyboard moves between query and results like the original", "[par2-search]")
{
	C_SEARCH_FIXTURE Fixture;
	Fixture.Document("document", u8s(u8"바늘 문서"));
	Fixture.Card("document", "card", u8s(u8"바늘 카드"), 1024);
	Fixture.Show();
	const HWND hQuery = Fixture.Dialog.QueryHwnd();
	const HWND hResults = Fixture.Dialog.ResultsHwnd();
	CHECK(::GetFocus() == hQuery);
	Fixture.Type(L"바늘");
	REQUIRE(Fixture.Rows() == 2);

	// 입력 칸의 Enter 는 아무것도 열지 않는다.
	Fixture.Key(hQuery, VK_RETURN);
	CHECK(Fixture.Activations.empty());
	CHECK(Fixture.Dialog.IsVisible());

	Fixture.Key(hQuery, VK_TAB);
	CHECK(::GetFocus() == hResults);
	CHECK(::SendMessageW(hResults, LVM_GETNEXTITEM, static_cast<WPARAM>(-1), LVNI_FOCUSED) == 0);
	CHECK(::SendMessageW(hResults, LVM_GETSELECTEDCOUNT, 0, 0) == 0);

	Fixture.Key(hResults, VK_TAB);
	CHECK(::GetFocus() == hQuery);
	DWORD nStart = 0;
	DWORD nEnd = 0;
	::SendMessageW(hQuery, EM_GETSEL, reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd));
	CHECK(nStart == 0);
	CHECK(nEnd == 2);

	Fixture.Key(hQuery, VK_TAB);
	Fixture.Key(hResults, VK_RETURN);
	REQUIRE(Fixture.Activations.size() == 1);
	CHECK(Fixture.Activations[0].first == "document");
	CHECK_FALSE(Fixture.Activations[0].second.has_value());

	// 다시 띄우면 결과는 그대로이고 입력 칸이 전체 선택된 채 초점을 받는다.
	// 앞 단계의 선택이 남으면 판별이 안 되므로 먼저 선택을 푼다.
	::SendMessageW(hQuery, EM_SETSEL, 1, 1);
	Fixture.Show();
	CHECK(Fixture.Dialog.IsVisible());
	CHECK(::GetFocus() == hQuery);
	CHECK(Fixture.Rows() == 2);
	::SendMessageW(hQuery, EM_GETSEL, reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd));
	CHECK(nStart == 0);
	CHECK(nEnd == 2);

	Fixture.Key(hQuery, VK_ESCAPE);
	CHECK_FALSE(Fixture.Dialog.IsVisible());
	CHECK(::IsWindow(Fixture.Dialog.Hwnd()));
	Fixture.Show();
	Fixture.Key(hResults, VK_ESCAPE);
	CHECK_FALSE(Fixture.Dialog.IsVisible());
	Fixture.Show();
	::SendMessageW(Fixture.Dialog.Hwnd(), WM_CLOSE, 0, 0);
	CHECK_FALSE(Fixture.Dialog.IsVisible());
	CHECK(::IsWindow(Fixture.Dialog.Hwnd()));
}

TEST_CASE("PAR2-SEARCH composing syllables are not searched until they are committed", "[par2-search]")
{
	C_SEARCH_FIXTURE Fixture;
	Fixture.BindRecorder();
	Fixture.Show();
	const HWND hQuery = Fixture.Dialog.QueryHwnd();
	Fixture.Type(L"가");
	Fixture.Type(L"나");
	// 원본은 지연 없이 글자마다 검색한다.
	CHECK(Fixture.Queries == std::vector<std::string>{ u8s(u8"가"), u8s(u8"가나") });

	Fixture.Composition = L"ㄷ";
	::SendMessageW(hQuery, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L"ㄷ"));
	CHECK(window_text(hQuery) == L"가나ㄷ");
	CHECK(Fixture.Queries.size() == 2);

	Fixture.Composition.clear();
	::SendMessageW(hQuery, WM_IME_ENDCOMPOSITION, 0, 0);
	REQUIRE(Fixture.Queries.size() == 3);
	CHECK(Fixture.Queries.back() == u8s(u8"가나ㄷ"));
	// 본문이 그대로면 다시 검색하지 않는다.
	::SendMessageW(hQuery, WM_IME_ENDCOMPOSITION, 0, 0);
	CHECK(Fixture.Queries.size() == 3);
}

TEST_CASE("PAR2-SEARCH a failed search clears the rows and keeps the label", "[par2-search]")
{
	C_SEARCH_FIXTURE Fixture;
	Fixture.Document("document", u8s(u8"바늘 문서"));
	Fixture.Show();
	Fixture.Dialog.Search(L"바늘");
	REQUIRE(Fixture.Rows() == 1);
	CHECK(window_text(Fixture.Dialog.QueryHwnd()).empty());

	Fixture.BindRecorder();
	Fixture.DocumentResult = storage::E_REPO_RESULT::Failed;
	Fixture.Dialog.Search(L"바늘");
	CHECK(Fixture.Rows() == 0);
	CHECK(Fixture.Label() == L"1개 결과");
	REQUIRE(Fixture.Errors.size() == 1);
	Fixture.Dialog.ActivateRow(0);
	CHECK(Fixture.Activations.empty());

	Fixture.Bind(nullptr);
	Fixture.Dialog.Search(L"바늘");
	CHECK(Fixture.Errors.size() == 2);
	// 빈 질의는 저장소 없이도 안내 상태다.
	Fixture.Dialog.Search(L"");
	CHECK(Fixture.Errors.size() == 2);
	CHECK(Fixture.Label() == L"검색어를 입력하세요.");
}

TEST_CASE("PAR2-SEARCH window opens at the original size over its owner until the user moves it",
	"[par2-search]")
{
	C_SEARCH_FIXTURE Fixture;
	Fixture.Show();
	const HWND hDialog = Fixture.Dialog.Hwnd();
	const UINT nDpi = ::GetDpiForWindow(hDialog);
	RECT Client{};
	::GetClientRect(hDialog, &Client);
	CHECK(Client.right == ::MulDiv(680, static_cast<int>(nDpi), 96));
	CHECK(Client.bottom == ::MulDiv(480, static_cast<int>(nDpi), 96));
	CHECK(window_text(hDialog) == L"문서와 카드 검색");
	CHECK(::GetWindow(hDialog, GW_OWNER) == Fixture.Owner());

	wchar_t Header[32]{};
	const wchar_t* Expected[] = { L"종류", L"문서", L"일치 내용" };
	for (int nColumn = 0; nColumn < 3; ++nColumn)
	{
		LVCOLUMNW Column{};
		Column.mask = LVCF_TEXT;
		Column.pszText = Header;
		Column.cchTextMax = 32;
		REQUIRE(::SendMessageW(Fixture.Dialog.ResultsHwnd(), LVM_GETCOLUMNW, static_cast<WPARAM>(nColumn),
			reinterpret_cast<LPARAM>(&Column)));
		CHECK(std::wstring(Column.pszText) == Expected[nColumn]);
	}

	RECT First{};
	::GetWindowRect(hDialog, &First);
	::SendMessageW(hDialog, WM_ENTERSIZEMOVE, 0, 0);
	::SetWindowPos(hDialog, nullptr, First.left + 40, First.top + 30, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
	::SendMessageW(hDialog, WM_EXITSIZEMOVE, 0, 0);
	// 시험 이름은 옛 판단("옮기기 전까지")이다. 원본은 옮긴 뒤에도 다시 띄우면 가운데에 둔다(실측).
	RECT Dragged{};
	::GetWindowRect(hDialog, &Dragged);
	CHECK(Dragged.left == First.left + 40);
	// 떠 있는 창을 다시 띄우라고 해도 옮기지 않는다.
	Fixture.Show();
	RECT Still{};
	::GetWindowRect(hDialog, &Still);
	CHECK(Still.left == Dragged.left);
	CHECK(Still.top == Dragged.top);
	Fixture.Dialog.Hide();
	Fixture.Show();
	RECT Again{};
	::GetWindowRect(hDialog, &Again);
	CHECK(Again.left == First.left);
	CHECK(Again.top == First.top);
}
