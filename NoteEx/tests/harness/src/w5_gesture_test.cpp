// W5 S4 [W5-gesture] 와 S2 [W5-ime-leave] 의 페이지 절반 - 닫기 조작, 닫은 뒤 포커스, 조합 중 이탈 거부.
// 원본 대조 정본은 ui/document_page.py, ui/editor/card_editor.py, ui/main_window.py 다.
// 창 단축키는 실제 액셀러레이터 표를 시험 창에 걸고, 시험 창이 CMain 과 같은 처분(IDM_BACK·
// IDM_CARD_LIST -> BackToList)을 대신한다. 실제 C_MAIN 의 명령 결선은 w5_app_command_test.cpp 가 본다.
// CMain 의 WM_ACTIVATE 보호는 여기서 닿지 않는다. 실입력은 만들지 않고 모든 조작은 시험 창 자신에게
// 보내는 메시지다.
#include <catch_amalgamated.hpp>

#include "CCardList.h"
#include "CDocumentListShell.h"
#include "CTextEditor.h"
#include "CDocumentPage.h"
#include "Resource.h"
#include "pynote/harness/win32_harness.h"

#include <commctrl.h>
#include <imm.h>

#ifdef CreateEvent
#undef CreateEvent
#endif

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/draft_coordinator.h"
#include "pynote/core/application/save_coordinator.h"
#include "pynote/core/application/window_lifecycle.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/storage/migration_runner.h"
#include "pynote/core/storage/repositories.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "NoteExCore")
#pragma comment(lib, "comctl32")

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	namespace shell = pynote::shell;
	using pynote::harness::TestWindow;

	std::wstring window_text(HWND _hWnd)
	{
		std::wstring Text(static_cast<std::size_t>(::GetWindowTextLengthW(_hWnd)) + 1, L'\0');
		Text.resize(static_cast<std::size_t>(::GetWindowTextW(_hWnd, Text.data(), static_cast<int>(Text.size()))));
		return(Text);
	}

	constexpr unsigned KEY_NONE = 0;
	constexpr unsigned KEY_SHIFT = 1;
	constexpr unsigned KEY_CTRL = 2;
	constexpr unsigned KEY_ALT = 4;

	// 액셀러레이터와 컨트롤은 GetKeyState 로 수식 키를 읽는다 - 호출 스레드의 키 상태만 바꾸고 되돌린다.
	class C_MODIFIERS
	{
	public:
		explicit C_MODIFIERS(unsigned _nMask)
		{
			REQUIRE(::GetKeyboardState(m_Previous) != FALSE);
			BYTE Keys[256]{};
			std::memcpy(Keys, m_Previous, sizeof(Keys));
			const auto Set = [&Keys](int _nKey, bool _bDown) { Keys[_nKey] = static_cast<BYTE>(_bDown ? 0x80 : 0x00); };
			for (const int nKey : { VK_SHIFT, VK_LSHIFT }) { Set(nKey, (_nMask & KEY_SHIFT) != 0); }
			for (const int nKey : { VK_CONTROL, VK_LCONTROL }) { Set(nKey, (_nMask & KEY_CTRL) != 0); }
			for (const int nKey : { VK_MENU, VK_LMENU }) { Set(nKey, (_nMask & KEY_ALT) != 0); }
			for (const int nKey : { VK_RSHIFT, VK_RCONTROL, VK_RMENU, VK_LWIN, VK_RWIN }) { Set(nKey, false); }
			REQUIRE(::SetKeyboardState(Keys) != FALSE);
		}
		~C_MODIFIERS() { ::SetKeyboardState(m_Previous); }
		C_MODIFIERS(const C_MODIFIERS&) = delete;
		C_MODIFIERS& operator=(const C_MODIFIERS&) = delete;

	private:
		BYTE m_Previous[256]{};
	};

	// ---- IME: 읽기 seam 에 각본을 넣고 실제 WM_IME_* 메시지를 보낸다 ----
	struct S_IME_SCRIPT
	{
		std::wstring sResult;
		std::wstring sComposition;
		int nCursor{ 0 };
	};

	class C_IME
	{
	public:
		C_IME() : m_pScript(std::make_shared<S_IME_SCRIPT>()) {}

		auto Reader() const
		{
			return([pScript = m_pScript](HWND, LPARAM _lParam, auto* _pSnapshot) -> bool
				{
					if ((_lParam & GCS_RESULTSTR) != 0) { _pSnapshot->sResult = pScript->sResult; }
					if ((_lParam & GCS_COMPSTR) != 0) { _pSnapshot->sComposition = pScript->sComposition; }
					if ((_lParam & GCS_CURSORPOS) != 0) { _pSnapshot->nCompositionCursor = pScript->nCursor; }
					return(true);
				});
		}

		void Preedit(HWND _hWnd, std::wstring _sComposition)
		{
			m_pScript->nCursor = static_cast<int>(_sComposition.size());
			m_pScript->sComposition = std::move(_sComposition);
			::SendMessageW(_hWnd, WM_IME_STARTCOMPOSITION, 0, 0);
			::SendMessageW(_hWnd, WM_IME_COMPOSITION, 0, GCS_COMPSTR | GCS_CURSORPOS);
		}

		void Commit(HWND _hWnd, std::wstring _sResult)
		{
			m_pScript->sResult = std::move(_sResult);
			::SendMessageW(_hWnd, WM_IME_COMPOSITION, 0, GCS_RESULTSTR);
			::SendMessageW(_hWnd, WM_IME_ENDCOMPOSITION, 0, 0);
		}

		// lParam 0 은 조합 취소다(원본 빈 QInputMethodEvent).
		void Cancel(HWND _hWnd) const
		{
			::SendMessageW(_hWnd, WM_IME_COMPOSITION, 0, 0);
			::SendMessageW(_hWnd, WM_IME_ENDCOMPOSITION, 0, 0);
		}

	private:
		std::shared_ptr<S_IME_SCRIPT> m_pScript;
	};

	class C_GESTURE_PAGE
	{
	public:
		inline static const std::string DocumentId = "document-w5-gesture";
		inline static const std::string OtherDocumentId = "document-w5-gesture-other";
		inline static const std::string WorkspaceId = "window-w5-gesture";

		C_GESTURE_PAGE()
			: m_Path(std::filesystem::temp_directory_path() /
				("NoteEx-W5-gesture-" + std::to_string(::GetCurrentProcessId()) + "-" +
				std::to_string(++s_nSequence) + ".db")), m_Repositories(m_Database),
			  m_DraftStore(m_Database, m_Repositories),
			  m_Parent(pynote::harness::TestWindowOptions{ L"W5 gesture page", 960, 480, true })
		{
			this->remove_();
			REQUIRE(m_Database.Open(m_Path.string()));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, m_Path.string());
			REQUIRE(Runner.Run(m_Database) == storage::E_MIGRATE_RESULT::Ok);
			for (const std::string& sId : { DocumentId, OtherDocumentId })
			{
				domain::S_DOCUMENT Document;
				Document.sId = sId;
				Document.sTitle = sId;
				Document.nCreatedAtUs = 1000;
				Document.nUpdatedAtUs = 1000;
				REQUIRE(m_Repositories.CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
			}
			domain::S_WORKSPACE_WINDOW Workspace;
			REQUIRE(m_Repositories.SaveWorkspaceWindow(
				WorkspaceId, { DocumentId }, DocumentId, &Workspace) == storage::E_REPO_RESULT::Ok);
			m_CardService = std::make_unique<app::C_CARD_SERVICE>(m_Database, m_Repositories, m_Parser,
				[this]() { return(++m_nClock); }, [this]() { return(this->next_id_("card-data")); });
			m_Drafts = std::make_unique<app::C_DRAFT_COORDINATOR>(m_DraftStore, 2000,
				[this]() { return(++m_nClock); }, [this]() { return(++m_nClock); },
				[this]() { return(++m_nClock * 1000); }, [this]()
				{
					m_DraftIds.push_back(this->next_id_("draft"));
					return(m_DraftIds.back());
				});
			m_Save = std::make_unique<app::C_SAVE_COORDINATOR>(m_Database, m_Repositories, *m_Drafts,
				[this]() { return(++m_nClock); }, [this]() { return(this->next_id_("save")); });
			m_hLeft = ::CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE,
				0, 0, 320, 480, m_Parent.hwnd(), reinterpret_cast<HMENU>(3001),
				::GetModuleHandleW(nullptr), nullptr);
			m_hRight = ::CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE,
				320, 0, 640, 480, m_Parent.hwnd(), reinterpret_cast<HMENU>(3002),
				::GetModuleHandleW(nullptr), nullptr);
			REQUIRE(m_hLeft != nullptr);
			REQUIRE(m_hRight != nullptr);
			m_Page = std::make_unique<C_DOCUMENT_PAGE>();
			REQUIRE(m_Page->Init(::GetModuleHandleW(nullptr), m_hLeft, m_hRight,
				m_Database, m_Repositories, *m_CardService, *m_Drafts, *m_Save,
				WorkspaceId, DocumentId, [this](HWND)
				{
					++m_nPrompts;
					return(LeaveChoice);
				}));
			m_Page->Editor().SetImeReader(Ime.Reader());
			m_Page->SetChangeNotifier([this]() { ++m_nChanges; });
			std::vector<ACCEL> Accelerators = shell::RuntimeAccelerators();
			m_hAccelerator = ::CreateAcceleratorTableW(Accelerators.data(), static_cast<int>(Accelerators.size()));
			REQUIRE(m_hAccelerator != nullptr);
			m_Parent.set_handler([this](UINT _uMessage, WPARAM _wParam, LPARAM, LRESULT& _Result)
				{
					const UINT nId = LOWORD(_wParam);
					if (_uMessage != WM_COMMAND || (nId != IDM_BACK && nId != IDM_CARD_LIST)) { return(false); }
					m_Page->BackToList();
					_Result = 0;
					return(true);
				});
		}

		~C_GESTURE_PAGE()
		{
			m_Parent.set_handler({});
			m_Page.reset();
			if (m_hAccelerator) { ::DestroyAcceleratorTable(m_hAccelerator); }
			m_Save.reset();
			m_Drafts.reset();
			m_CardService.reset();
			m_Database.Close();
			this->remove_();
		}

		C_GESTURE_PAGE(const C_GESTURE_PAGE&) = delete;
		C_GESTURE_PAGE& operator=(const C_GESTURE_PAGE&) = delete;

		C_DOCUMENT_PAGE& Page() { return(*m_Page); }
		HWND Editor() const { return(m_Page->EditorHwnd()); }
		HWND List() const { return(m_Page->CardListHwnd()); }
		HWND ListHost() const { return(m_hLeft); }
		HWND EditorHost() const { return(m_hRight); }
		int Prompts() const { return(m_nPrompts); }
		int Changes() const { return(m_nChanges); }
		storage::C_REPOSITORIES& Repositories() { return(m_Repositories); }

		// 원본 _paste(insertFromMimeData) 자리 - 사용자의 클립보드를 건드리지 않는다.
		void Paste(const std::wstring& _sText)
		{
			REQUIRE(m_Page->Editor().InsertText(_sText, E_TEXT_INPUT_SOURCE::Paste));
		}

		void Type(wchar_t _cText) { ::SendMessageW(this->Editor(), WM_CHAR, _cText, 1); }

		std::string CreateCard(const std::string& _sBody, const std::string& _sDocumentId = DocumentId)
		{
			domain::S_CARD Card;
			REQUIRE(m_CardService->CreateCard(_sDocumentId, _sBody, domain::E_CAPTURE_OPERATION_SOURCE::Typing,
				std::nullopt, &Card) == app::E_CARD_SERVICE_RESULT::Ok);
			if (_sDocumentId == DocumentId) { REQUIRE(m_Page->Refresh()); }
			return(Card.sId);
		}

		// 서비스는 빈 본문을 거부한다 - 원본 시험의 빈 카드는 저장소에 바로 만든다.
		std::string CreateEmptyCard()
		{
			domain::S_NEW_CAPTURE_OPERATION Operation;
			Operation.sId = this->next_id_("operation");
			Operation.sDocumentId = DocumentId;
			Operation.eSource = domain::E_CAPTURE_OPERATION_SOURCE::Typing;
			Operation.eSplitPolicy = domain::E_SPLIT_POLICY::Keep;
			Operation.nCreatedAtUs = 2000;
			domain::S_NEW_CARD Card;
			Card.sId = this->next_id_("card");
			Card.sRevisionId = this->next_id_("revision");
			Card.sEventId = this->next_id_("event");
			Card.nPositionKey = 1024;
			Card.eCardSource = domain::E_CARD_SOURCE::Typing;
			Card.eEventSource = domain::E_EVENT_SOURCE::Typing;
			Card.eRevisionSource = domain::E_REVISION_SOURCE::Edit;
			Card.nCreatedAtUs = 2001;
			std::vector<domain::S_CARD> Created;
			REQUIRE(m_Repositories.CreateCards(Operation, { Card }, &Created) == storage::E_REPO_RESULT::Ok);
			REQUIRE(m_Page->Refresh());
			return(Card.sId);
		}

		std::vector<domain::S_CARD> Cards()
		{
			std::vector<domain::S_CARD> Result;
			REQUIRE(m_Repositories.ListCards(DocumentId, &Result) == storage::E_REPO_RESULT::Ok);
			return(Result);
		}

		domain::S_CARD Card(const std::string& _sCardId)
		{
			domain::S_CARD Result;
			REQUIRE(m_Repositories.GetCard(_sCardId, &Result) == storage::E_REPO_RESULT::Ok);
			return(Result);
		}

		std::size_t Revisions(const std::string& _sCardId)
		{
			std::vector<domain::S_CARD_REVISION> Result;
			REQUIRE(m_Repositories.ListRevisions(_sCardId, &Result) == storage::E_REPO_RESULT::Ok);
			return(Result.size());
		}

		std::vector<domain::S_DRAFT> Drafts()
		{
			std::vector<domain::S_DRAFT> Result;
			REQUIRE(m_Repositories.ListDrafts(DocumentId, &Result) == storage::E_REPO_RESULT::Ok);
			return(Result);
		}

		// 살아 있는 편집 세션(초안 코디네이터가 들고 있는 것)이다.
		std::optional<app::S_DRAFT_SESSION> Session() const
		{
			for (auto it = m_DraftIds.rbegin(); it != m_DraftIds.rend(); ++it)
			{
				if (const auto Value = m_Drafts->Session(*it)) { return(Value); }
			}
			return(std::nullopt);
		}

		std::string EditorCard() const
		{
			const auto Value = this->Session();
			return(Value && Value->sCardId ? *Value->sCardId : std::string{});
		}

		bool CoordinatorComposing() const
		{
			const auto Value = this->Session();
			return(Value && m_Drafts->IsImeComposing(Value->sDraftId));
		}

		POINT RowPoint(std::size_t _nRow) const
		{
			const S_DIP_RECT Row = m_Page->CardList().RowRectDip(_nRow);
			return(POINT{ Row.nLeft + Row.nWidth / 2, Row.nTop + Row.nHeight / 2 });
		}

		void ClickRow(std::size_t _nRow)
		{
			const POINT Point = this->RowPoint(_nRow);
			::SendMessageW(this->List(), WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(Point.x, Point.y));
			::SendMessageW(this->List(), WM_LBUTTONUP, 0, MAKELPARAM(Point.x, Point.y));
			pynote::harness::drain_messages();
		}

		void RightClickRow(std::size_t _nRow)
		{
			const POINT Point = this->RowPoint(_nRow);
			::SendMessageW(this->List(), WM_RBUTTONDOWN, MK_RBUTTON, MAKELPARAM(Point.x, Point.y));
			::SendMessageW(this->List(), WM_RBUTTONUP, 0, MAKELPARAM(Point.x, Point.y));
			pynote::harness::drain_messages();
		}

		// 원본 _empty_point: 목록 영역 오른쪽 아래 귀퉁이 안쪽.
		void ClickEmpty()
		{
			RECT Client{};
			::GetClientRect(this->List(), &Client);
			const POINT Point{ Client.right - 11, Client.bottom - 11 };
			REQUIRE_FALSE(m_Page->CardList().HitTestRow(Point).has_value());
			::SendMessageW(this->List(), WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(Point.x, Point.y));
			::SendMessageW(this->List(), WM_LBUTTONUP, 0, MAKELPARAM(Point.x, Point.y));
			pynote::harness::drain_messages();
		}

		// 돌려주는 값은 누름의 결과다 - 참이면 닫기 조작으로 받았고 0 이면 기본 처리다.
		LRESULT MouseBack(WORD _nButton = XBUTTON1)
		{
			const LRESULT nPress =
				::SendMessageW(this->Editor(), WM_XBUTTONDOWN, MAKEWPARAM(0, _nButton), MAKELPARAM(10, 10));
			::SendMessageW(this->Editor(), WM_XBUTTONUP, MAKEWPARAM(0, _nButton), MAKELPARAM(10, 10));
			pynote::harness::drain_messages();
			return(nPress);
		}

		// 제품과 같은 프레임 라우팅(사전 번역 -> 액셀러레이터)에 키 하나를 넣는다.
		void Shortcut(UINT _nKey, unsigned _nModifiers = KEY_NONE)
		{
			const C_MODIFIERS Held(_nModifiers);
			const bool bAlt = (_nModifiers & KEY_ALT) != 0;
			MSG Message{ this->Editor(), static_cast<UINT>(bAlt ? WM_SYSKEYDOWN : WM_KEYDOWN), _nKey,
				static_cast<LPARAM>(bAlt ? 0x20000001 : 0x00000001), 0, { 0, 0 } };
			REQUIRE(shell::RouteFrameMessage(&Message, m_Parent.hwnd(),
				[this](MSG* _pMessage) { return(m_Page->PreTranslateMessage(_pMessage)); }, m_hAccelerator));
			pynote::harness::drain_messages();
		}

		C_IME Ime;
		C_DOCUMENT_PAGE::E_LEAVE_CHOICE LeaveChoice{ C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Save };

	private:
		std::string next_id_(const char* _pszPrefix)
		{
			return(std::string(_pszPrefix) + "-" + std::to_string(++m_nId));
		}

		void remove_() const
		{
			std::error_code Error;
			std::filesystem::remove(m_Path, Error);
			std::filesystem::remove(m_Path.string() + "-wal", Error);
			std::filesystem::remove(m_Path.string() + "-shm", Error);
		}

		std::filesystem::path m_Path;
		storage::C_DATABASE m_Database;
		storage::C_REPOSITORIES m_Repositories;
		app::C_REPOSITORY_DRAFT_STORE m_DraftStore;
		domain::C_PARAGRAPH_PARSER m_Parser;
		std::unique_ptr<app::C_CARD_SERVICE> m_CardService;
		std::unique_ptr<app::C_DRAFT_COORDINATOR> m_Drafts;
		std::unique_ptr<app::C_SAVE_COORDINATOR> m_Save;
		TestWindow m_Parent;
		HWND m_hLeft{};
		HWND m_hRight{};
		HACCEL m_hAccelerator{};
		std::unique_ptr<C_DOCUMENT_PAGE> m_Page;
		std::vector<std::string> m_DraftIds;
		std::int64_t m_nClock{ 2000 };
		std::uint64_t m_nId{};
		int m_nPrompts{ 0 };
		int m_nChanges{ 0 };
		inline static std::atomic<unsigned long> s_nSequence{};
	};

	// 원본 test_clean_connected_preedit_blocks_every_leave_entrypoint 의 앞부분: 깨끗한 연결 카드에
	// 조합 글자만 띄운다. 돌려주는 값은 거부 뒤에 같은 세션·카드·리비전인지 대조할 기준이다.
	struct S_PREEDIT_BASE
	{
		std::string sDraftId;
		std::string sCardId;
		std::size_t nRevisions{ 0 };
	};

	S_PREEDIT_BASE start_clean_preedit(C_GESTURE_PAGE& _Fixture)
	{
		_Fixture.Paste(L"clean IME 카드");
		const auto Session = _Fixture.Session();
		REQUIRE(Session);
		REQUIRE_FALSE(Session->bDirty);
		S_PREEDIT_BASE Base{ Session->sDraftId, _Fixture.EditorCard(), 0 };
		Base.nRevisions = _Fixture.Revisions(Base.sCardId);
		_Fixture.Ime.Preedit(_Fixture.Editor(), L"ㅎ");
		REQUIRE(_Fixture.CoordinatorComposing());
		REQUIRE_FALSE(_Fixture.Session()->bDirty);
		return(Base);
	}

	// 원본 시험의 뒷부분: 같은 세션·카드, 조합 유지, 새 리비전 없음, 대화상자 없음. 조합을 비우면 풀린다.
	void require_preedit_held(C_GESTURE_PAGE& _Fixture, const S_PREEDIT_BASE& _Base)
	{
		REQUIRE(_Fixture.Page().HasSession());
		const auto Session = _Fixture.Session();
		REQUIRE(Session);
		REQUIRE(Session->sDraftId == _Base.sDraftId);
		REQUIRE(_Fixture.EditorCard() == _Base.sCardId);
		REQUIRE(_Fixture.CoordinatorComposing());
		REQUIRE(_Fixture.Page().Editor().IsComposing());
		REQUIRE(window_text(_Fixture.Editor()) == L"clean IME 카드");
		REQUIRE(_Fixture.Revisions(_Base.sCardId) == _Base.nRevisions);
		REQUIRE(_Fixture.Prompts() == 0);
		_Fixture.Ime.Cancel(_Fixture.Editor());
		REQUIRE_FALSE(_Fixture.CoordinatorComposing());
	}

	// 원본 test_card_open_focuses_single_editor 의 앞부분: 붙여넣어 만든 카드를 닫고 포커스를 목록에 둔다.
	std::string closed_card_with_list_focus(C_GESTURE_PAGE& _Fixture)
	{
		_Fixture.Paste(L"열 카드");
		const std::string sCardId = _Fixture.EditorCard();
		REQUIRE(_Fixture.Page().CloseEditor() != app::E_LEAVE_RESULT::Denied);
		pynote::harness::drain_messages();
		REQUIRE_FALSE(_Fixture.Page().HasSession());
		::SetFocus(_Fixture.List());
		REQUIRE(::GetFocus() == _Fixture.List());
		return(sCardId);
	}
}

// 대응 원본: tests/ui/test_card_editor.py::test_ime_preedit_cannot_become_permanent_revision
TEST_CASE("PLAN-W5-0001 IME preedit cannot become a permanent revision",
	"[W5-ime-leave][PLAN-W5-0001][WTL-CAP-TI-004]")
{
	C_GESTURE_PAGE Fixture;
	const std::string sCardId = Fixture.CreateEmptyCard();
	const domain::S_CARD Before = Fixture.Card(sCardId);
	REQUIRE(Before.sBody.empty());
	REQUIRE(Fixture.Page().OpenCard(sCardId));
	Fixture.Ime.Preedit(Fixture.Editor(), L"ㅎ");

	REQUIRE_FALSE(Fixture.Page().Save());
	const domain::S_CARD Kept = Fixture.Card(sCardId);
	REQUIRE(Kept.sBody == Before.sBody);
	REQUIRE(Kept.sCurrentRevisionId == Before.sCurrentRevisionId);
	REQUIRE(Kept.nUpdatedAtUs == Before.nUpdatedAtUs);
	REQUIRE(Fixture.Revisions(sCardId) == 1);
	REQUIRE(Fixture.Session());
	REQUIRE(Fixture.CoordinatorComposing());

	Fixture.Ime.Commit(Fixture.Editor(), L"한");
	REQUIRE_FALSE(Fixture.CoordinatorComposing());
	REQUIRE(Fixture.Page().Save());
	REQUIRE(Fixture.Card(sCardId).sBody == "\xed\x95\x9c");
	REQUIRE(Fixture.Revisions(sCardId) == 2);
}

// 대응 원본: tests/ui/test_card_editor.py::test_back_button_closes_editor_like_cancel
TEST_CASE("PLAN-W5-0006 back button closes the editor like cancel",
	"[W5-gesture][PLAN-W5-0006][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	const std::string sCardId = Fixture.CreateCard("back button card");
	REQUIRE(Fixture.Page().OpenCard(sCardId));
	// 앞으로 버튼(XBUTTON2)은 닫기 조작이 아니다.
	Fixture.MouseBack(XBUTTON2);
	REQUIRE(Fixture.Page().HasSession());

	Fixture.MouseBack();
	REQUIRE_FALSE(Fixture.Page().HasSession());
	REQUIRE(::IsWindowVisible(Fixture.Editor()));
	REQUIRE(::IsWindowEnabled(Fixture.Editor()));
	REQUIRE(window_text(Fixture.Editor()).empty());
	Fixture.Type(L'a');
	REQUIRE(window_text(Fixture.Editor()) == L"a");
}

// 대응 원본: tests/ui/test_card_editor.py::test_back_button_without_session_is_left_to_default_handling
TEST_CASE("PLAN-W5-0007 back button without a session is left to default handling",
	"[W5-gesture][PLAN-W5-0007][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	// 원본은 누름 자체가 편집면에 클릭 포커스를 준다 - 이어지는 타이핑은 편집면에 들어간다.
	::SetFocus(Fixture.List());
	REQUIRE(Fixture.MouseBack() == 0);
	REQUIRE(::GetFocus() == Fixture.Editor());
	REQUIRE(::IsWindowVisible(Fixture.Editor()));
	// 닫기가 돌았다면 목록 포커스 단계가 이력 화면을 걷으므로, 이력 화면이 그대로면 기본 처리다.
	Fixture.Page().ShowHistory();
	REQUIRE(Fixture.MouseBack() == 0);
	REQUIRE(Fixture.Page().IsHistoryVisible());
	REQUIRE_FALSE(Fixture.Page().HasSession());
	REQUIRE(Fixture.Prompts() == 0);
	// 원본 mode_stack 은 편집면까지 이력 화면으로 바꾼다.
	REQUIRE_FALSE(::IsWindowVisible(Fixture.Editor()));
}

// 대응 원본: tests/ui/test_card_editor.py::test_back_button_on_dirty_editor_runs_leave_gate
TEST_CASE("PLAN-W6-0029 W5 gesture back button on a dirty editor runs the leave gate",
	"[W5-gesture][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	REQUIRE(Fixture.Page().OpenCard(Fixture.CreateCard("dirty back card")));
	Fixture.Type(L'!');
	REQUIRE(Fixture.Page().HasDirtySession());
	Fixture.LeaveChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Cancel;
	Fixture.MouseBack();
	REQUIRE(Fixture.Page().HasSession());
	REQUIRE(Fixture.Prompts() == 1);
	REQUIRE(::GetFocus() == Fixture.Editor());
	Fixture.LeaveChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Discard;
	Fixture.MouseBack();
	REQUIRE_FALSE(Fixture.Page().HasSession());
	REQUIRE(Fixture.Prompts() == 2);
}

// 대응 원본: tests/ui/test_editor_split_and_last_tab.py::test_focus_editor_targets_single_surface_while_card_connected
TEST_CASE("PLAN-W5-0017 focus editor targets the single surface while a card is connected",
	"[W5-gesture][PLAN-W5-0017][WTL-CAP-TI-023]")
{
	C_GESTURE_PAGE Fixture;
	const std::string sCardId = Fixture.CreateCard("focus editor card");
	REQUIRE(Fixture.Page().OpenCard(sCardId));
	Fixture.Page().FocusCardList();
	REQUIRE(::GetFocus() == Fixture.List());

	Fixture.Page().FocusEditor();
	REQUIRE(Fixture.EditorCard() == sCardId);
	REQUIRE(::GetFocus() == Fixture.Editor());
	// 원본 분할기의 둘째 칸: 편집면의 부모는 목록 pane 오른쪽의 편집 pane 이다.
	REQUIRE(::GetParent(Fixture.Editor()) == Fixture.EditorHost());
	RECT ListPane{};
	RECT EditorPane{};
	::GetWindowRect(Fixture.ListHost(), &ListPane);
	::GetWindowRect(Fixture.EditorHost(), &EditorPane);
	REQUIRE(EditorPane.left >= ListPane.right);

	// 원본 focus_editor 는 이력 화면에서도 카드 화면으로 돌아온다.
	Fixture.Page().ShowHistory();
	REQUIRE(Fixture.Page().IsHistoryVisible());
	Fixture.Page().FocusEditor();
	REQUIRE_FALSE(Fixture.Page().IsHistoryVisible());
	REQUIRE(::GetFocus() == Fixture.Editor());
}

// 대응 원본: tests/ui/test_editor_split_and_last_tab.py::test_back_action_closes_editor_like_cancel
// (닫기 게이트 절반. 저장 실패 뒤에만 묻는 자동 저장은 W6 이라 대장 ID 를 달지 않는다)
TEST_CASE("W5 gesture back action closes the editor and keep editing keeps it",
	"[W5-gesture][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	const std::string sCardId = Fixture.CreateCard("back action card");
	REQUIRE(Fixture.Page().OpenCard(sCardId));
	Fixture.Shortcut(VK_ESCAPE);
	REQUIRE_FALSE(Fixture.Page().HasSession());
	REQUIRE(::GetFocus() == Fixture.Editor());

	REQUIRE(Fixture.Page().OpenCard(sCardId));
	Fixture.Type(L'!');
	Fixture.LeaveChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Cancel;
	Fixture.Shortcut(VK_ESCAPE);
	REQUIRE(Fixture.EditorCard() == sCardId);
	REQUIRE(::GetFocus() == Fixture.Editor());

	Fixture.LeaveChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Discard;
	Fixture.Shortcut(VK_ESCAPE);
	REQUIRE_FALSE(Fixture.Page().HasSession());
	REQUIRE(::GetFocus() == Fixture.Editor());
}

// 대응 원본: tests/ui/test_editor_split_and_last_tab.py::test_back_action_without_session_focuses_card_list
TEST_CASE("W5 gesture escape accelerator on an unopened card list focuses the list",
	"[W5-gesture][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	Fixture.CreateCard("unopened card");
	::SetFocus(Fixture.Editor());
	REQUIRE_FALSE(Fixture.Page().HasSession());
	Fixture.Shortcut(VK_ESCAPE);
	REQUIRE(::GetFocus() == Fixture.List());
	REQUIRE_FALSE(Fixture.Page().HasSession());
	REQUIRE(::GetParent(Fixture.Editor()) == Fixture.EditorHost());
}

// 대응 원본: src/pynote/ui/main_window.py _focus_card_list 의 이력 화면 갈래 - 대응 원본 없음(전용 파이썬
// 시험이 없다). 이력 화면에서는 닫지 않고 카드 화면으로만 돌아온다.
TEST_CASE("W5 gesture back action in the history view returns to the cards without closing",
	"[W5-gesture][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	const std::string sCardId = Fixture.CreateCard("history view card");
	REQUIRE(Fixture.Page().OpenCard(sCardId));
	Fixture.Page().ShowHistory();
	Fixture.Shortcut(VK_ESCAPE);
	REQUIRE_FALSE(Fixture.Page().IsHistoryVisible());
	REQUIRE(Fixture.EditorCard() == sCardId);
	REQUIRE(::GetFocus() == Fixture.List());
}

// 대응 원본: tests/ui/test_immediate_paste_and_composer_draft.py::test_empty_click_auto_saves_and_returns_focus_to_editor
// (닫기와 포커스 절반. 자동 저장은 W6 이라 저장 선택을 주입한다)
TEST_CASE("W5 gesture empty click closes a dirty editor after the save choice",
	"[W5-gesture][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	Fixture.Paste(L"autosave base");
	const std::string sCardId = Fixture.EditorCard();
	Fixture.Type(L'!');
	REQUIRE(Fixture.Page().HasDirtySession());
	Fixture.ClickEmpty();
	REQUIRE(Fixture.Card(sCardId).sBody == "autosave base!");
	REQUIRE_FALSE(Fixture.Page().HasSession());
	REQUIRE(::GetFocus() == Fixture.Editor());
}

// 대응 원본: tests/ui/test_immediate_paste_and_composer_draft.py::test_empty_click_without_session_is_handler_noop
TEST_CASE("PLAN-W5-0021 empty click without a session is a handler noop",
	"[W5-gesture][PLAN-W5-0021][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	Fixture.ClickEmpty();
	REQUIRE_FALSE(Fixture.Page().HasSession());
	REQUIRE(Fixture.Cards().empty());
	// 닫기 게이트가 돌았다면 목록 포커스 단계가 이력 화면을 걷는다.
	Fixture.Page().ShowHistory();
	REQUIRE(Fixture.Page().OnEmptyAreaClicked());
	REQUIRE(Fixture.Page().IsHistoryVisible());
	REQUIRE(Fixture.Prompts() == 0);
}

// 대응 원본: tests/ui/test_main_window_integration.py::test_window_deactivate_during_ime_never_opens_dialog_or_blocks_event
// (페이지 절반. 비활성화가 부르는 Protect 다. 저장 실패 상태 표시는 W6, CMain 결선은 이 시험 밖이다)
TEST_CASE("W5 ime leave deactivation protection during composition writes nothing and asks nothing",
	"[W5-ime-leave][WTL-CAP-TI-004]")
{
	C_GESTURE_PAGE Fixture;
	Fixture.Paste(L"IME switch card");
	const std::string sCardId = Fixture.EditorCard();
	Fixture.Type(L'!');
	REQUIRE(Fixture.Page().HasDirtySession());
	const std::size_t nRevisions = Fixture.Revisions(sCardId);
	REQUIRE(Fixture.Drafts().empty());
	Fixture.Ime.Preedit(Fixture.Editor(), L"ㅎ");

	REQUIRE_FALSE(Fixture.Page().Protect());
	REQUIRE(Fixture.Drafts().empty());
	REQUIRE(Fixture.Revisions(sCardId) == nRevisions);
	REQUIRE(Fixture.Prompts() == 0);

	Fixture.Ime.Cancel(Fixture.Editor());
	REQUIRE(Fixture.Page().Protect());
	REQUIRE(Fixture.Drafts().size() == 1);
	REQUIRE(Fixture.Page().Save());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_card_open_focuses_single_editor (external)
TEST_CASE("PLAN-W5-0032 outside card open focuses the single editor",
	"[W5-gesture][PLAN-W5-0032][WTL-CAP-TI-023]")
{
	C_GESTURE_PAGE Fixture;
	const std::string sCardId = closed_card_with_list_focus(Fixture);
	REQUIRE(Fixture.Page().OpenCard(sCardId));
	pynote::harness::drain_messages();
	REQUIRE(Fixture.EditorCard() == sCardId);
	REQUIRE(::GetFocus() == Fixture.Editor());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_card_open_focuses_single_editor (click)
TEST_CASE("PLAN-W5-0033 card click focuses the single editor",
	"[W5-gesture][PLAN-W5-0033][WTL-CAP-TI-023]")
{
	C_GESTURE_PAGE Fixture;
	const std::string sCardId = closed_card_with_list_focus(Fixture);
	Fixture.ClickRow(0);
	REQUIRE(Fixture.EditorCard() == sCardId);
	REQUIRE(::GetFocus() == Fixture.Editor());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_card_open_focuses_single_editor (enter)
TEST_CASE("PLAN-W5-0034 card Enter focuses the single editor",
	"[W5-gesture][PLAN-W5-0034][WTL-CAP-TI-023]")
{
	C_GESTURE_PAGE Fixture;
	const std::string sCardId = closed_card_with_list_focus(Fixture);
	REQUIRE(::SendMessageW(Fixture.List(), LB_SETCURSEL, 0, 0) == 0);
	::SendMessageW(Fixture.List(), WM_KEYDOWN, VK_RETURN, 1);
	pynote::harness::drain_messages();
	REQUIRE(Fixture.EditorCard() == sCardId);
	REQUIRE(::GetFocus() == Fixture.Editor());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_card_open_focuses_single_editor (context)
TEST_CASE("PLAN-W5-0035 card context menu open focuses the single editor",
	"[W5-gesture][PLAN-W5-0035][WTL-CAP-TI-023]")
{
	C_GESTURE_PAGE Fixture;
	const std::string sCardId = closed_card_with_list_focus(Fixture);
	Fixture.Page().SetContextMenuExecutor([](HMENU _hMenu, POINT) -> UINT
		{ return(::GetMenuItemID(_hMenu, 0)); });
	Fixture.RightClickRow(0);
	REQUIRE(Fixture.EditorCard() == sCardId);
	REQUIRE(::GetFocus() == Fixture.Editor());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_click_close_focuses_editor
TEST_CASE("PLAN-W5-0036 empty click close focuses the editor",
	"[W5-gesture][PLAN-W5-0036][WTL-CAP-TI-023]")
{
	C_GESTURE_PAGE Fixture;
	Fixture.Paste(L"card to close");
	Fixture.ClickEmpty();
	REQUIRE(::GetFocus() == Fixture.Editor());
	REQUIRE_FALSE(Fixture.Page().HasSession());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_close_then_paste_creates_next_card
TEST_CASE("PLAN-W5-0038 close then paste creates the next card",
	"[W5-gesture][PLAN-W5-0038][WTL-CAP-TI-023]")
{
	C_GESTURE_PAGE Fixture;
	Fixture.Paste(L"first card");
	Fixture.ClickEmpty();
	REQUIRE(::GetFocus() == Fixture.Editor());
	Fixture.Paste(L"second card");
	const auto Cards = Fixture.Cards();
	REQUIRE(Cards.size() == 2);
	REQUIRE(Cards[0].sBody == "first card");
	REQUIRE(Cards[1].sBody == "second card");
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_connected_close_paths_focus_editor (mouse-back)
TEST_CASE("PLAN-W5-0040 connected mouse back close focuses the editor",
	"[W5-gesture][PLAN-W5-0040][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	Fixture.Paste(L"mouse-back");
	Fixture.MouseBack();
	REQUIRE(::GetFocus() == Fixture.Editor());
	REQUIRE_FALSE(Fixture.Page().HasSession());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_connected_close_paths_focus_editor (escape-action)
TEST_CASE("W5 gesture escape accelerator closes a connected card onto the editor",
	"[W5-gesture][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	Fixture.Paste(L"escape-action");
	Fixture.Shortcut(VK_ESCAPE);
	REQUIRE(::GetFocus() == Fixture.Editor());
	REQUIRE_FALSE(Fixture.Page().HasSession());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_connected_close_paths_focus_editor (alt-left-action)
TEST_CASE("W5 gesture alt left accelerator closes a connected card onto the editor",
	"[W5-gesture][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	Fixture.Paste(L"alt-left-action");
	Fixture.Shortcut(VK_LEFT, KEY_ALT);
	REQUIRE(::GetFocus() == Fixture.Editor());
	REQUIRE_FALSE(Fixture.Page().HasSession());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_surface_list_actions_focus_list (escape-action)
TEST_CASE("W5 gesture escape accelerator on the empty surface reaches the card list",
	"[W5-gesture][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	::SetFocus(Fixture.Editor());
	Fixture.Shortcut(VK_ESCAPE);
	REQUIRE(::GetFocus() == Fixture.List());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_surface_list_actions_focus_list (card-list-action)
TEST_CASE("W5 gesture card list accelerator on the empty surface reaches the card list",
	"[W5-gesture][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	::SetFocus(Fixture.Editor());
	Fixture.Shortcut('P', KEY_CTRL | KEY_SHIFT);
	REQUIRE(::GetFocus() == Fixture.List());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_surface_close_gestures_keep_editor_focus (empty-click)
TEST_CASE("PLAN-W5-0045 empty surface empty click keeps editor focus",
	"[W5-gesture][PLAN-W5-0045][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	::SetFocus(Fixture.Editor());
	Fixture.ClickEmpty();
	REQUIRE(::GetFocus() == Fixture.Editor());
	REQUIRE_FALSE(Fixture.Page().HasSession());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_surface_close_gestures_keep_editor_focus (mouse-back)
TEST_CASE("PLAN-W5-0047 empty surface mouse back keeps editor focus",
	"[W5-gesture][PLAN-W5-0047][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	::SetFocus(Fixture.Editor());
	Fixture.MouseBack();
	REQUIRE(::GetFocus() == Fixture.Editor());
	REQUIRE_FALSE(Fixture.Page().HasSession());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_real_failure_modal_keep_editing_restores_focus
// (계속 편집 절반. 자동 저장 실패에서만 묻는 흐름은 W6 이라 대장 ID 를 달지 않는다)
TEST_CASE("W5 gesture keep editing at the leave prompt restores editor focus",
	"[W5-gesture][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	Fixture.Paste(L"modal base");
	Fixture.Type(L'!');
	Fixture.LeaveChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Cancel;
	Fixture.ClickEmpty();
	REQUIRE(Fixture.Prompts() == 1);
	REQUIRE(Fixture.Page().HasSession());
	REQUIRE(::GetFocus() == Fixture.Editor());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_clean_connected_preedit_blocks_every_leave_entrypoint (escape)
TEST_CASE("W5 ime leave escape accelerator leaves a clean connected preedit in place",
	"[W5-ime-leave][WTL-CAP-TI-004]")
{
	C_GESTURE_PAGE Fixture;
	const S_PREEDIT_BASE Base = start_clean_preedit(Fixture);
	Fixture.Shortcut(VK_ESCAPE);
	require_preedit_held(Fixture, Base);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_clean_connected_preedit_blocks_every_leave_entrypoint (empty-click)
TEST_CASE("PLAN-W5-0051 clean connected preedit blocks the empty click leave",
	"[W5-ime-leave][PLAN-W5-0051][WTL-CAP-TI-004]")
{
	C_GESTURE_PAGE Fixture;
	const S_PREEDIT_BASE Base = start_clean_preedit(Fixture);
	Fixture.ClickEmpty();
	require_preedit_held(Fixture, Base);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_clean_connected_preedit_blocks_every_leave_entrypoint (mouse-back)
TEST_CASE("PLAN-W5-0053 clean connected preedit blocks the mouse back leave",
	"[W5-ime-leave][PLAN-W5-0053][WTL-CAP-TI-004]")
{
	C_GESTURE_PAGE Fixture;
	const S_PREEDIT_BASE Base = start_clean_preedit(Fixture);
	Fixture.MouseBack();
	require_preedit_held(Fixture, Base);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_clean_connected_preedit_blocks_every_leave_entrypoint (other-card)
TEST_CASE("PLAN-W5-0054 clean connected preedit blocks opening another card",
	"[W5-ime-leave][PLAN-W5-0054][WTL-CAP-TI-004]")
{
	C_GESTURE_PAGE Fixture;
	const S_PREEDIT_BASE Base = start_clean_preedit(Fixture);
	const std::string sOtherCardId = Fixture.CreateCard("another card");
	REQUIRE_FALSE(Fixture.Page().OpenCard(sOtherCardId));
	require_preedit_held(Fixture, Base);
}

// 대응 원본: src/pynote/ui/editor/card_editor.py can_leave_editor·protect_now·save_current 의 조합 거부 -
// 대응 원본 없음(파이썬 시험은 진입점별이고 이 게이트 묶음의 전용 시험이 없다). 문서를 떠나는 쪽은
// 페이지가 볼 수 있는 승인·보호·파괴 명령까지다.
TEST_CASE("W5 ime leave composing preedit refuses approval protection and destructive commands",
	"[W5-ime-leave][WTL-CAP-TI-004]")
{
	C_GESTURE_PAGE Fixture;
	const std::string sOtherCardId = Fixture.CreateCard("untouched card");
	const S_PREEDIT_BASE Base = start_clean_preedit(Fixture);
	REQUIRE(Fixture.Page().CanLeave() == app::E_LEAVE_RESULT::Denied);
	REQUIRE(Fixture.Page().RequestLeave() == app::E_LEAVE_RESULT::Denied);
	REQUIRE_FALSE(Fixture.Page().Protect());
	REQUIRE_FALSE(Fixture.Page().DeleteCards({ sOtherCardId }));
	REQUIRE_FALSE(Fixture.Page().MoveCard(sOtherCardId, Base.sCardId));
	REQUIRE_FALSE(Fixture.Card(sOtherCardId).nDeletedAtUs);
	REQUIRE_FALSE(Fixture.Page().Save());
	REQUIRE(Fixture.Page().HasSaveFailed());
	// 뒤로 버튼은 조합 중에는 기본 처리다(원본 _closes_by_shortcut) - 닫기가 돌지 않는다.
	Fixture.Page().ShowHistory();
	REQUIRE(Fixture.MouseBack() == 0);
	REQUIRE(Fixture.Page().IsHistoryVisible());
	require_preedit_held(Fixture, Base);
}

// 대응 원본: src/pynote/ui/editor/card_editor.py open_card 의 같은 카드 갈래(떠나는 것이 아니라 묻지
// 않는다) - 대응 원본 없음.
TEST_CASE("W5 ime leave reopening the connected card during composition is not a leave",
	"[W5-ime-leave][WTL-CAP-TI-004]")
{
	C_GESTURE_PAGE Fixture;
	const S_PREEDIT_BASE Base = start_clean_preedit(Fixture);
	REQUIRE(Fixture.Page().OpenCard(Base.sCardId));
	require_preedit_held(Fixture, Base);
}

// 대응 원본: src/pynote/ui/editor/card_editor.py _protect_empty_surface 의 조합 거부 - 대응 원본 없음.
TEST_CASE("W5 ime leave composing preedit on the empty surface refuses leave and card open",
	"[W5-ime-leave][WTL-CAP-TI-004]")
{
	C_GESTURE_PAGE Fixture;
	const std::string sCardId = Fixture.CreateCard("waiting card");
	Fixture.Ime.Preedit(Fixture.Editor(), L"ㅎ");
	REQUIRE(Fixture.Page().CanLeave() == app::E_LEAVE_RESULT::Denied);
	REQUIRE(Fixture.Page().RequestLeave() == app::E_LEAVE_RESULT::Denied);
	REQUIRE_FALSE(Fixture.Page().Protect());
	REQUIRE_FALSE(Fixture.Page().OpenCard(sCardId));
	REQUIRE_FALSE(Fixture.Page().HasSession());
	REQUIRE(Fixture.Page().Editor().IsComposing());

	Fixture.Ime.Cancel(Fixture.Editor());
	REQUIRE(Fixture.Page().CanLeave() == app::E_LEAVE_RESULT::ApprovedClean);
	REQUIRE(Fixture.Page().OpenCard(sCardId));
}

// 대응 원본: src/pynote/ui/editor/card_editor.py _connect_pending_card 의 was_composing 승계 - 대응 원본 없음.
TEST_CASE("W5 ime leave paste during composition connects a composing draft",
	"[W5-ime-leave][WTL-CAP-TI-004]")
{
	C_GESTURE_PAGE Fixture;
	Fixture.Ime.Preedit(Fixture.Editor(), L"ㅎ");
	REQUIRE_FALSE(Fixture.Page().HasSession());
	Fixture.Paste(L"pasted while composing");
	REQUIRE(Fixture.Page().HasSession());
	REQUIRE(Fixture.Page().Editor().IsComposing());
	REQUIRE(Fixture.CoordinatorComposing());
}

// 대응 원본 없음. 페이지 정리는 거부할 수 없으므로 조합 중에도 확정된 본문은 초안으로 남아야 한다.
TEST_CASE("W5 ime leave cleanup during composition still protects the committed text",
	"[W5-ime-leave][WTL-CAP-TI-004]")
{
	C_GESTURE_PAGE Fixture;
	Fixture.Paste(L"committed");
	Fixture.Type(L'!');
	Fixture.Ime.Preedit(Fixture.Editor(), L"ㅎ");
	REQUIRE(Fixture.Page().Cleanup());
	const auto Drafts = Fixture.Drafts();
	REQUIRE(Drafts.size() == 1);
	REQUIRE(Drafts.front().sDraftText == "committed!");
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_reopening_connected_card_has_bounded_signal_side_effects
// (card_opened 신호는 네이티브에 없다 - 소비처가 W6 기동 복구 억제라 대장 ID 를 달지 않는다)
TEST_CASE("W5 gesture reopening the connected card has bounded side effects",
	"[W5-gesture][WTL-CAP-TI-023]")
{
	C_GESTURE_PAGE Fixture;
	Fixture.Paste(L"already connected card");
	const std::string sCardId = Fixture.EditorCard();
	const std::string sDraftId = Fixture.Session()->sDraftId;
	const std::size_t nRevisions = Fixture.Revisions(sCardId);
	const int nChanges = Fixture.Changes();
	const int nScroll = Fixture.Page().CardList().ScrollOffsetDip();
	::SetFocus(Fixture.List());
	::SendMessageW(Fixture.List(), WM_KEYDOWN, VK_RETURN, 1);
	pynote::harness::drain_messages();
	REQUIRE(::GetFocus() == Fixture.Editor());
	REQUIRE(Fixture.EditorCard() == sCardId);
	REQUIRE(Fixture.Session()->sDraftId == sDraftId);
	REQUIRE(Fixture.Changes() == nChanges);
	REQUIRE(Fixture.Revisions(sCardId) == nRevisions);
	REQUIRE(Fixture.Page().CardList().Projection()->CurrentCardId() == std::optional<std::string>(sCardId));
	REQUIRE(Fixture.Page().CardList().ScrollOffsetDip() == nScroll);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_empty_surface_empty_click_creates_no_card
TEST_CASE("PLAN-W5-0062 empty surface empty click creates no card",
	"[W5-gesture][PLAN-W5-0062][WTL-CAP-FI-097]")
{
	C_GESTURE_PAGE Fixture;
	REQUIRE_FALSE(Fixture.Page().HasSession());
	Fixture.ClickEmpty();
	REQUIRE(::GetFocus() == Fixture.Editor());
	REQUIRE_FALSE(Fixture.Page().HasSession());
	REQUIRE(Fixture.Cards().empty());
}

// 대응 원본: tests/ui/test_card_editor.py::test_workspace_keeps_one_editable_surface_without_input_stack
// 와 tests/ui/test_single_editor_surface.py::test_single_surface_structure_and_state_contract
// (편집면 구조 절반. 저장 단추와 상태 문구는 W6 이라 대장 ID 를 달지 않는다)
TEST_CASE("W5 gesture the single editable surface survives open resize and close",
	"[W5-gesture][WTL-CAP-TI-023]")
{
	C_GESTURE_PAGE Fixture;
	const std::string sCardId = Fixture.CreateCard("surface card");
	const auto require_surface = [&Fixture]()
		{
			REQUIRE(::IsWindowVisible(Fixture.Editor()));
			REQUIRE(::IsWindowEnabled(Fixture.Editor()));
			REQUIRE(::GetParent(Fixture.Editor()) == Fixture.EditorHost());
			REQUIRE(::IsWindowVisible(Fixture.List()));
		};
	require_surface();
	REQUIRE(Fixture.Page().OpenCard(sCardId));
	REQUIRE(Fixture.EditorCard() == sCardId);
	require_surface();
	::MoveWindow(Fixture.EditorHost(), 320, 0, 1000, 480, TRUE);
	Fixture.Page().Layout();
	require_surface();
	REQUIRE(Fixture.Page().CloseEditor() != app::E_LEAVE_RESULT::Denied);
	require_surface();
}

// 대응 원본 없음. document_page.py open_card 가 먼저 거절하는 것은 없는 카드와 다른 문서의 카드뿐이고,
// 삭제 카드는 카드 화면으로 돌아와 행을 드러낸 뒤 card_editor.open_card 가 거절한다.
TEST_CASE("W5 gesture outside open refuses a card of another document or a deleted card",
	"[W5-gesture][WTL-CAP-TI-023]")
{
	C_GESTURE_PAGE Fixture;
	const std::string sForeignId = Fixture.CreateCard("foreign card", C_GESTURE_PAGE::OtherDocumentId);
	const std::string sDeletedId = Fixture.CreateCard("deleted card");
	REQUIRE(Fixture.Page().DeleteCards({ sDeletedId }));
	REQUIRE_FALSE(Fixture.Page().OpenCard(sForeignId));
	REQUIRE_FALSE(Fixture.Page().OpenCard(sDeletedId));
	REQUIRE_FALSE(Fixture.Page().OpenCard("no-such-card"));
	REQUIRE_FALSE(Fixture.Page().HasSession());
}

// 대응 원본 없음. 삭제 카드 열기는 카드 화면으로 돌아온 뒤에 거절하며 지금 카드를 닫지도 묻지도 않는다.
// 다른 문서의 카드는 화면도 바꾸지 않는다. 원본의 "카드 열기 실패" 알림은 W7 이다.
TEST_CASE("W5 gesture outside open of a deleted card shows the cards and keeps the open card",
	"[W5-gesture][WTL-CAP-TI-023]")
{
	C_GESTURE_PAGE Fixture;
	const std::string sForeignId = Fixture.CreateCard("foreign card", C_GESTURE_PAGE::OtherDocumentId);
	const std::string sDeletedId = Fixture.CreateCard("deleted card");
	REQUIRE(Fixture.Page().DeleteCards({ sDeletedId }));
	const std::string sOpenId = Fixture.CreateCard("open card");
	REQUIRE(Fixture.Page().OpenCard(sOpenId));
	Fixture.Type(L'!');
	Fixture.Page().ShowHistory();

	REQUIRE_FALSE(Fixture.Page().OpenCard(sForeignId));
	REQUIRE(Fixture.Page().IsHistoryVisible());
	REQUIRE_FALSE(Fixture.Page().OpenCard(sDeletedId));
	REQUIRE_FALSE(Fixture.Page().IsHistoryVisible());
	REQUIRE(Fixture.EditorCard() == sOpenId);
	REQUIRE(Fixture.Page().HasDirtySession());
	REQUIRE(Fixture.Prompts() == 0);
}
