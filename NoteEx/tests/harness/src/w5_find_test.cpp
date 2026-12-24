#include <catch_amalgamated.hpp>

#include <atlbase.h>

#include "CDocumentListShell.h"
#include "CDocumentPage.h"
#include "CFindBar.h"
#include "CTextEditor.h"
#include "Resource.h"
#include "pynote/harness/win32_harness.h"

#include <commctrl.h>

// windows.h 의 CreateEvent 매크로가 repositories.h 의 멤버 이름을 바꾸기 전에 걷는다 -
// CDocumentPage.cpp·다른 하네스 TU 와 같은 순서 계약이다.
#ifdef CreateEvent
#undef CreateEvent
#endif

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/draft_coordinator.h"
#include "pynote/core/application/save_coordinator.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/storage/migration_runner.h"
#include "pynote/core/storage/repositories.h"

#include <D2DWrapp/D2DBrushCache.h>
#include <D2DWrapp/D2DDevice.h>
#include <D2DWrapp/D2DSwapTarget.h>
#include <D2DWrapp/D2DText.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#pragma comment(lib, "D2DWrapp")
#pragma comment(lib, "NoteExCore")
#pragma comment(lib, "Ole32")
#pragma comment(lib, "comctl32")

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::TestWindow;

	constexpr unsigned KEY_SHIFT = 1;
	constexpr unsigned KEY_CTRL = 2;
	constexpr unsigned KEY_ALT = 4;

	// GetKeyState 는 스레드 키 상태를 본다 - 요청한 보조 키만 눌린 상태를 만들고 되돌린다.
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

	void press(HWND _hWnd, UINT _nKey, unsigned _nModifiers = 0, wchar_t _ch = 0)
	{
		const C_MODIFIERS Held(_nModifiers);
		const bool bSystem = (_nModifiers & KEY_ALT) != 0 && (_nModifiers & KEY_CTRL) == 0;
		const LPARAM lContext = (_nModifiers & KEY_ALT) != 0 ? 0x20000000 : 0;
		::SendMessageW(_hWnd, bSystem ? WM_SYSKEYDOWN : WM_KEYDOWN, _nKey, 1 | lContext);
		if (_ch != 0) { ::SendMessageW(_hWnd, bSystem ? WM_SYSCHAR : WM_CHAR, _ch, 1 | lContext); }
		::SendMessageW(_hWnd, bSystem ? WM_SYSKEYUP : WM_KEYUP, _nKey,
			static_cast<LPARAM>(0xC0000001u) | lContext);
	}

	void type_text(HWND _hWnd, std::wstring_view _sText)
	{
		for (const wchar_t ch : _sText)
		{
			const SHORT nScan = ::VkKeyScanW(ch);
			press(_hWnd, nScan == -1 ? VK_PACKET : LOBYTE(nScan), 0, ch);
		}
	}

	LRESULT can_undo(HWND _hWnd) { return(::SendMessageW(_hWnd, EM_CANUNDO, 0, 0)); }

	std::wstring window_text(HWND _hWnd)
	{
		std::wstring sText(static_cast<std::size_t>(::GetWindowTextLengthW(_hWnd)) + 1, L'\0');
		sText.resize(static_cast<std::size_t>(::GetWindowTextW(_hWnd, sText.data(), static_cast<int>(sText.size()))));
		return(sText);
	}

	void set_clipboard_text(HWND _hOwner, const std::wstring& _sText)
	{
		REQUIRE(pynote::harness::wait_until(
			[_hOwner]() { return(::OpenClipboard(_hOwner) != FALSE); }, std::chrono::milliseconds(2000)));
		REQUIRE(::EmptyClipboard());
		const SIZE_T nBytes = (_sText.size() + 1) * sizeof(wchar_t);
		HGLOBAL hText = ::GlobalAlloc(GMEM_MOVEABLE, nBytes);
		REQUIRE(hText != nullptr);
		void* pText = ::GlobalLock(hText);
		REQUIRE(pText != nullptr);
		std::memcpy(pText, _sText.c_str(), nBytes);
		::GlobalUnlock(hText);
		REQUIRE(::SetClipboardData(CF_UNICODETEXT, hText) == hText);
		REQUIRE(::CloseClipboard());
	}

	std::wstring clipboard_text(HWND _hOwner)
	{
		REQUIRE(pynote::harness::wait_until(
			[_hOwner]() { return(::OpenClipboard(_hOwner) != FALSE); }, std::chrono::milliseconds(2000)));
		std::wstring sResult;
		if (const HANDLE hData = ::GetClipboardData(CF_UNICODETEXT))
		{
			if (const auto* pText = static_cast<const wchar_t*>(::GlobalLock(hData)))
			{
				sResult = pText;
				::GlobalUnlock(hData);
			}
		}
		REQUIRE(::CloseClipboard());
		return(sResult);
	}

	std::string to_utf8(std::wstring_view _sValue)
	{
		const int nRequired = ::WideCharToMultiByte(CP_UTF8, 0, _sValue.data(),
			static_cast<int>(_sValue.size()), nullptr, 0, nullptr, nullptr);
		std::string sResult(static_cast<std::size_t>(nRequired), '\0');
		::WideCharToMultiByte(CP_UTF8, 0, _sValue.data(), static_cast<int>(_sValue.size()),
			sResult.data(), nRequired, nullptr, nullptr);
		return(sResult);
	}

	struct S_ITEM
	{
		std::wstring sText;
		bool bEnabled;
	};

	std::vector<S_ITEM> read_menu(HMENU _hMenu)
	{
		std::vector<S_ITEM> Items;
		const int nCount = ::GetMenuItemCount(_hMenu);
		for (int i = 0; i < nCount; ++i)
		{
			wchar_t Text[64]{};
			MENUITEMINFOW Info{};
			Info.cbSize = sizeof(Info);
			Info.fMask = MIIM_FTYPE | MIIM_STATE | MIIM_STRING;
			Info.dwTypeData = Text;
			Info.cch = 64;
			REQUIRE(::GetMenuItemInfoW(_hMenu, static_cast<UINT>(i), TRUE, &Info) != FALSE);
			if ((Info.fType & MFT_SEPARATOR) != 0) { Items.push_back(S_ITEM{ L"---", false }); continue; }
			Items.push_back(S_ITEM{ Text, (Info.fState & MFS_DISABLED) == 0 });
		}
		return(Items);
	}

	// ---- 컨트롤 단독 픽스처 ----
	class C_EDITOR
	{
	public:
		explicit C_EDITOR(bool _bServices = false)
			: m_Host(pynote::harness::TestWindowOptions{ L"W5 find editor", 900, 700, true })
		{
			if (_bServices)
			{
				REQUIRE(m_Device.Initialize());
				REQUIRE(m_Text.Initialize(&m_Device));
				REQUIRE(m_Brushes.Initialize(&m_Device));
				Editor.AttachRenderServices(&m_Device, &m_Brushes, &m_Text);
			}
			RECT Frame{ 0, 0, 500, 300 };
			REQUIRE(Editor.Create(m_Host.hwnd(), Frame, nullptr,
				WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL, WS_EX_CLIENTEDGE,
				static_cast<UINT>(IDC_DOCUMENT_EDITOR)) != nullptr);
			Editor.SetContentChangedHandler([this](const auto&) { ++nChanges; });
			::SetFocus(Editor.m_hWnd);
			pynote::harness::drain_messages();
		}

		~C_EDITOR()
		{
			Editor.SetContentChangedHandler({});
			if (Editor.IsWindow()) { Editor.DestroyWindow(); }
		}

		C_EDITOR(const C_EDITOR&) = delete;
		C_EDITOR& operator=(const C_EDITOR&) = delete;

		HWND Hwnd() const { return(Editor.m_hWnd); }
		HWND Host() const { return(m_Host.hwnd()); }
		std::wstring Text() const { return(Editor.PlainText()); }
		std::pair<std::size_t, std::size_t> Selection() const
		{
			return { Editor.Anchor(), Editor.CursorPosition() };
		}

		void Load(const std::wstring& _sText, std::size_t _nCursor = 0)
		{
			Editor.LoadText(_sText, _nCursor);
			nChanges = 0;
		}

		// Shift+방향 키로 방향 있는 선택을 만든다.
		void Select(const std::wstring& _sText, std::size_t _nAnchor, std::size_t _nCursor)
		{
			this->Load(_sText, _nAnchor);
			const UINT nKey = _nCursor > _nAnchor ? VK_RIGHT : VK_LEFT;
			for (int i = 0; i < 64 && Editor.CursorPosition() != _nCursor; ++i) { press(this->Hwnd(), nKey, KEY_SHIFT); }
			REQUIRE(Editor.Anchor() == _nAnchor);
			REQUIRE(Editor.CursorPosition() == _nCursor);
			nChanges = 0;
		}

		POINT Point(std::size_t _nPosition)
		{
			POINT Result{};
			CAPTURE(_nPosition);
			REQUIRE(Editor.PointFromPosition(_nPosition, &Result));
			return(Result);
		}

		SIZE Client() const
		{
			RECT Rect{};
			REQUIRE(::GetClientRect(Editor.m_hWnd, &Rect) != FALSE);
			return(SIZE{ Rect.right, Rect.bottom });
		}

		void VScroll(UINT _nCode) { ::SendMessageW(this->Hwnd(), WM_VSCROLL, _nCode, 0); }
		void HScroll(UINT _nCode) { ::SendMessageW(this->Hwnd(), WM_HSCROLL, _nCode, 0); }
		bool HasHorizontalBar() const { return((::GetWindowLongPtrW(this->Hwnd(), GWL_STYLE) & WS_HSCROLL) != 0); }

	private:
		// 선언 순서 = 편집기가 장치 서비스보다 먼저 파괴된다.
		d2d::C_D2D_DEVICE m_Device;
		d2d::C_D2D_TEXT m_Text;
		d2d::C_D2D_BRUSH_CACHE m_Brushes;
		TestWindow m_Host;

	public:
		C_TEXT_EDITOR Editor;
		int nChanges{ 0 };
	};

	// 프레임의 바탕이 아닌 화소 수다. FLIP_DISCARD 라 present 앞의 갈고리에서 읽는다.
	std::size_t ink(C_EDITOR& _Editor)
	{
		std::size_t nCount = 0;
		bool bCaptured = false;
		_Editor.Editor.SetFrameCaptureHook([&](ID2D1DeviceContext* _pDc)
			{
				CComPtr<ID2D1Image> pImage;
				_pDc->GetTarget(&pImage);
				CComPtr<ID2D1Bitmap1> pTarget;
				if (!pImage || FAILED(pImage->QueryInterface(__uuidof(ID2D1Bitmap1),
					reinterpret_cast<void**>(&pTarget)))) { return; }
				const D2D1_SIZE_U Size = pTarget->GetPixelSize();
				const D2D1_BITMAP_PROPERTIES1 Properties = D2D1::BitmapProperties1(
					D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
					D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
				CComPtr<ID2D1Bitmap1> pCopy;
				if (FAILED(_pDc->CreateBitmap(Size, nullptr, 0, Properties, &pCopy))) { return; }
				_pDc->Flush();
				if (FAILED(pCopy->CopyFromBitmap(nullptr, pTarget, nullptr))) { return; }
				_pDc->Flush();
				D2D1_MAPPED_RECT Mapped{};
				if (FAILED(pCopy->Map(D2D1_MAP_OPTIONS_READ, &Mapped))) { return; }
				UINT32 nBackground = 0;
				std::memcpy(&nBackground, Mapped.bits + Mapped.pitch + 4, 4);
				for (UINT nY = 0; nY < Size.height; ++nY)
				{
					for (UINT nX = 0; nX < Size.width; ++nX)
					{
						UINT32 nPixel = 0;
						std::memcpy(&nPixel, Mapped.bits + static_cast<std::size_t>(nY) * Mapped.pitch + nX * 4ull, 4);
						if (nPixel != nBackground) { ++nCount; }
					}
				}
				pCopy->Unmap();
				bCaptured = true;
			});
		REQUIRE(_Editor.Editor.Render());
		_Editor.Editor.SetFrameCaptureHook({});
		REQUIRE(bCaptured);
		return(nCount);
	}

	// ---- 진짜 DB 위의 페이지 픽스처 ----
	class C_FIND_PAGE
	{
	public:
		inline static const std::string Document = "document-w5-find";
		inline static const std::string WorkspaceId = "window-w5-find";

		C_FIND_PAGE()
			: m_Path(std::filesystem::temp_directory_path() /
				("NoteEx-W5-find-" + std::to_string(::GetCurrentProcessId()) + "-" +
				std::to_string(++s_nSequence) + ".db")), m_Repositories(m_Database),
			  m_DraftStore(m_Database, m_Repositories),
			  m_Parent(pynote::harness::TestWindowOptions{ L"W5 find page", 1200, 480, true })
		{
			this->remove_();
			REQUIRE(m_Database.Open(m_Path.string()));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, m_Path.string());
			REQUIRE(Runner.Run(m_Database) == storage::E_MIGRATE_RESULT::Ok);
			domain::S_DOCUMENT Row;
			Row.sId = Document;
			Row.sTitle = Document;
			Row.nCreatedAtUs = 1000;
			Row.nUpdatedAtUs = 1000;
			REQUIRE(m_Repositories.CreateDocument(Row) == storage::E_REPO_RESULT::Ok);
			domain::S_WORKSPACE_WINDOW Workspace;
			REQUIRE(m_Repositories.SaveWorkspaceWindow(
				WorkspaceId, { Document }, Document, &Workspace) == storage::E_REPO_RESULT::Ok);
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
				320, 0, 880, 480, m_Parent.hwnd(), reinterpret_cast<HMENU>(3002),
				::GetModuleHandleW(nullptr), nullptr);
			REQUIRE(m_hLeft != nullptr);
			REQUIRE(m_hRight != nullptr);
			m_Page = std::make_unique<C_DOCUMENT_PAGE>();
			REQUIRE(m_Page->Init(::GetModuleHandleW(nullptr), m_hLeft, m_hRight,
				m_Database, m_Repositories, *m_CardService, *m_Drafts, *m_Save,
				WorkspaceId, Document,
				[](HWND) { return(C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Save); }));
			m_Page->Layout();
			pynote::harness::drain_messages();
		}

		~C_FIND_PAGE()
		{
			m_Page.reset();
			m_Save.reset();
			m_Drafts.reset();
			m_CardService.reset();
			m_Database.Close();
			this->remove_();
		}

		C_FIND_PAGE(const C_FIND_PAGE&) = delete;
		C_FIND_PAGE& operator=(const C_FIND_PAGE&) = delete;

		C_DOCUMENT_PAGE& Page() { return(*m_Page); }
		C_TEXT_EDITOR& Editor() { return(m_Page->Editor()); }
		HWND Hwnd() const { return(m_Page->EditorHwnd()); }
		HWND EditorHost() const { return(m_hRight); }
		HWND ListHost() const { return(m_hLeft); }
		TestWindow& Parent() { return(m_Parent); }
		HWND Find() const { return(m_Page->FindHwnd()); }
		HWND Replace() const { return(m_Page->ReplaceHwnd()); }
		HWND Bar() const { return(::GetParent(this->Find())); }
		HWND BarControl(UINT _nId) const
		{
			const HWND hControl = ::GetDlgItem(this->Bar(), static_cast<int>(_nId));
			REQUIRE(hControl != nullptr);
			return(hControl);
		}
		void Click(UINT _nId) { ::SendMessageW(this->BarControl(_nId), BM_CLICK, 0, 0); }

		int EditorTop() const
		{
			RECT Rect{};
			REQUIRE(::GetWindowRect(this->Hwnd(), &Rect) != FALSE);
			POINT Corner{ Rect.left, Rect.top };
			::ScreenToClient(m_hRight, &Corner);
			return(Corner.y);
		}

		// 빈 편집면에 붙여 넣으면 카드가 만들어지고 연결된다(원본 open_card 와 같은 상태).
		void Attach(const std::wstring& _sText)
		{
			REQUIRE(this->Editor().InsertText(_sText, E_TEXT_INPUT_SOURCE::Paste));
			REQUIRE(this->Session());
		}

		std::pair<std::size_t, std::size_t> Selection()
		{
			return { this->Editor().Anchor(), this->Editor().CursorPosition() };
		}

		std::optional<app::S_DRAFT_SESSION> Session() const
		{
			for (auto it = m_DraftIds.rbegin(); it != m_DraftIds.rend(); ++it)
			{
				if (const auto Value = m_Drafts->Session(*it)) { return(Value); }
			}
			return(std::nullopt);
		}

		std::size_t CardCount()
		{
			std::vector<domain::S_CARD> Cards;
			REQUIRE(m_Repositories.ListCards(Document, &Cards) == storage::E_REPO_RESULT::Ok);
			return(Cards.size());
		}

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
		std::unique_ptr<C_DOCUMENT_PAGE> m_Page;
		std::vector<std::string> m_DraftIds;
		std::int64_t m_nClock{ 2000 };
		std::uint64_t m_nId{};
		inline static std::atomic<unsigned long> s_nSequence{};
	};
}

// 대응 원본: tests/ui/test_card_editor.py::test_escape_with_selection_clears_only_selection
TEST_CASE("PLAN-W5-0003 escape with selection clears only selection", "[W5-find][WTL-CAP-FI-094][WTL-CAP-TI-019]")
{
	C_FIND_PAGE Fixture;
	Fixture.Attach(L"alpha beta");
	Fixture.Editor().SelectAll();
	int nBack = 0;
	Fixture.Parent().set_handler([&](UINT _uMessage, WPARAM _wParam, LPARAM, LRESULT& _nResult)
		{
			if (_uMessage != WM_COMMAND || LOWORD(_wParam) != IDM_BACK) { return(false); }
			++nBack;
			_nResult = 0;
			return(true);
		});
	const auto Table = pynote::shell::RuntimeAccelerators();
	const HACCEL hAccelerator = ::CreateAcceleratorTableW(
		const_cast<LPACCEL>(Table.data()), static_cast<int>(Table.size()));
	REQUIRE(hAccelerator != nullptr);
	const auto route = [&]()
	{
		MSG Escape{ Fixture.Hwnd(), WM_KEYDOWN, VK_ESCAPE, 1, 0, { 0, 0 } };
		return(pynote::shell::RouteFrameMessage(&Escape, Fixture.Parent().hwnd(),
			[&](MSG* _pMessage) { return(Fixture.Page().PreTranslateMessage(_pMessage)); }, hAccelerator));
	};
	// 선택이 있으면 편집면이 키를 가져가 back 액셀러레이터가 돌지 않는다.
	REQUIRE(route());
	REQUIRE(nBack == 0);
	REQUIRE_FALSE(Fixture.Editor().Anchor() != Fixture.Editor().CursorPosition());
	REQUIRE(Fixture.Editor().CursorPosition() == 10);
	REQUIRE(Fixture.Session());
	REQUIRE(Fixture.Editor().PlainText() == L"alpha beta");
	// 선택이 없으면 Esc 의 주인은 back 액셀러레이터다.
	MSG Escape{ Fixture.Hwnd(), WM_KEYDOWN, VK_ESCAPE, 1, 0, { 0, 0 } };
	REQUIRE_FALSE(Fixture.Page().PreTranslateMessage(&Escape));
	REQUIRE(route());
	REQUIRE(nBack == 1);
	Fixture.Parent().set_handler({});
	::DestroyAcceleratorTable(hAccelerator);
}

// 대응 원본: tests/ui/test_card_editor.py::test_f3_repeats_search_like_find_next
TEST_CASE("PLAN-W5-0004 f3 repeats search like find next", "[W5-find][WTL-CAP-FI-091][WTL-CAP-TI-020]")
{
	C_FIND_PAGE Fixture;
	Fixture.Attach(L"alpha beta alpha");
	const HWND hEditor = Fixture.Hwnd();
	// 검색어가 없으면 F3 는 찾기 막대를 연다.
	press(hEditor, VK_F3);
	REQUIRE(::IsWindowVisible(Fixture.Find()));
	REQUIRE_FALSE(::IsWindowVisible(Fixture.Replace()));
	::SetWindowTextW(Fixture.Find(), L"alpha");
	press(hEditor, VK_F3);
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(0, 5));
	press(hEditor, VK_F3);
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(11, 16));
	press(hEditor, VK_F3, KEY_SHIFT);
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(0, 5));
	// 찾기 막대 안에서 눌러도 같은 다음 찾기가 이어진다.
	press(Fixture.Find(), VK_F3);
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(11, 16));
}

// 대응 원본: tests/ui/test_card_editor.py::test_find_replace_wrap_font_zoom_and_dirty_close (닫기 선택 제외)
TEST_CASE("W5 find replace wrap and zoom on an attached card", "[W5-find][WTL-CAP-FI-092][WTL-CAP-FI-096]")
{
	C_FIND_PAGE Fixture;
	Fixture.Attach(L"alpha beta alpha");
	C_TEXT_EDITOR& Editor = Fixture.Editor();
	REQUIRE(Editor.FindText(L"beta", false, false));
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(6, 10));
	REQUIRE(Editor.ReplaceOne(L"beta", L"감마", false));
	REQUIRE(Editor.ReplaceAll(L"alpha", L"A", false) == 2);
	REQUIRE(Editor.PlainText() == L"A 감마 A");
	Editor.SetWrap(false);
	REQUIRE_FALSE(Editor.Wrap());
	const int nSize = Editor.FontPointSize();
	press(Fixture.Hwnd(), VK_OEM_PLUS, KEY_CTRL);
	REQUIRE(Editor.FontPointSize() > nSize);
	// 바꾼 본문은 초안 세션에 닿는다.
	REQUIRE(Fixture.Session());
	REQUIRE(Fixture.Session()->sText == to_utf8(L"A 감마 A"));
}

// 대응 원본 없음. 원본 QTextDocument.find 를 잰 표(probes/par2_ed-find_probe.out).
TEST_CASE("W5 find follows the measured search table", "[W5-find][WTL-CAP-FI-090][WTL-CAP-TI-003]")
{
	struct S_CASE
	{
		const wchar_t* pText;
		std::size_t nAnchor, nCursor;
		const wchar_t* pFind;
		bool bBackwards, bCase, bFound;
		std::size_t nResultAnchor, nResultCursor;
	};
	const S_CASE Cases[] =
	{
		{ L"aaa", 0, 0, L"aa", false, false, true, 0, 2 },
		{ L"aaa", 0, 2, L"aa", false, false, true, 0, 2 },
		{ L"aaa", 3, 3, L"aa", true, false, true, 1, 3 },
		{ L"aaa", 1, 3, L"aa", true, false, true, 0, 2 },
		{ L"abc abc", 0, 0, L"ABC", false, false, true, 0, 3 },
		{ L"abc abc", 0, 0, L"ABC", false, true, false, 0, 0 },
		{ L"abc abc", 1, 5, L"ABC", false, true, false, 0, 0 },
		{ L"abc abc", 1, 5, L"ABC", true, true, false, 7, 7 },
		{ L"ab\ncd ab", 0, 2, L"b\nc", false, false, false, 0, 0 },
		{ L"a\u00A0b a b", 0, 0, L"a b", false, false, true, 0, 3 },
		{ L"a\u00A0b a b", 0, 0, L"a\u00A0b", false, false, false, 0, 0 },
		{ L"x\u2028ab\u2028ab", 0, 0, L"ab", false, false, true, 2, 4 },
		{ L"xx\n\nxx", 4, 4, L"x", true, false, true, 1, 2 },
		{ L"xx\n\nxx", 3, 3, L"x", true, false, true, 1, 2 },
		{ L"stra\u00DFe strasse", 0, 0, L"SS", false, false, true, 11, 13 },
		{ L"stra\u00DFe STRASSE", 0, 0, L"\u00DF", false, false, true, 4, 5 },
		{ L"\u017F s S", 0, 0, L"s", false, false, true, 0, 1 },
		{ L"\u212A k K", 0, 0, L"k", false, false, true, 0, 1 },
		{ L"\u03A3 \u03C3 \u03C2", 1, 1, L"\u03C3", false, false, true, 2, 3 },
		{ L"\U00010400\U00010428 z", 0, 0, L"\U00010428", false, false, true, 0, 2 },
		{ L"\u0130 i I", 0, 0, L"i", false, false, true, 2, 3 },
		{ L"abc", 3, 3, L"abc", false, false, true, 0, 3 },
		{ L"abc", 0, 0, L"abc", true, false, true, 0, 3 },
	};
	C_EDITOR Fixture;
	int nRow = 0;
	for (const S_CASE& Case : Cases)
	{
		INFO("row " << nRow++);
		Fixture.Select(Case.pText, Case.nAnchor, Case.nCursor);
		REQUIRE(Fixture.Editor.FindText(Case.pFind, Case.bBackwards, Case.bCase) == Case.bFound);
		REQUIRE(Fixture.Selection() == std::make_pair(Case.nResultAnchor, Case.nResultCursor));
		REQUIRE(Fixture.nChanges == 0);
	}
}

// 대응 원본 없음. 원본 replace_one 을 잰 표(probes/par2_ed-find_probe.out, probe2.out).
TEST_CASE("W5 replace one replaces the selected match or the next one", "[W5-find][WTL-CAP-FI-092]")
{
	struct S_CASE
	{
		const wchar_t* pText;
		std::size_t nAnchor, nCursor;
		const wchar_t* pFind;
		const wchar_t* pWith;
		bool bReplaced;
		const wchar_t* pResult;
		std::size_t nResultCursor;
	};
	const S_CASE Cases[] =
	{
		{ L"alpha beta alpha", 0, 0, L"alpha", L"A", true, L"A beta alpha", 1 },
		{ L"alpha beta alpha", 0, 5, L"ALPHA", L"A", true, L"A beta alpha", 1 },
		{ L"alpha beta alpha", 5, 0, L"alpha", L"A", true, L"A beta alpha", 1 },
		{ L"ss x \u00DF", 0, 2, L"\u00DF", L"Q", true, L"Q x \u00DF", 1 },
		{ L"a\u00A0b", 0, 3, L"a b", L"Q", true, L"Q", 1 },
		{ L"a\u00A0b c", 5, 5, L"a b", L"Q", true, L"Q c", 1 },
		{ L"abc", 1, 1, L"zz", L"Q", false, L"abc", 0 },
		{ L"ab ab", 0, 2, L"ab", L"", true, L" ab", 0 },
		{ L"ab\ncd", 0, 0, L"zz", L"Q", false, L"ab\ncd", 0 },
	};
	C_EDITOR Fixture;
	int nRow = 0;
	for (const S_CASE& Case : Cases)
	{
		INFO("row " << nRow++);
		Fixture.Select(Case.pText, Case.nAnchor, Case.nCursor);
		REQUIRE(Fixture.Editor.ReplaceOne(Case.pFind, Case.pWith, false) == Case.bReplaced);
		REQUIRE(Fixture.Text() == Case.pResult);
		REQUIRE(Fixture.Selection() == std::make_pair(Case.nResultCursor, Case.nResultCursor));
		REQUIRE(Fixture.nChanges == (Case.bReplaced ? 1 : 0));
		REQUIRE((can_undo(Fixture.Hwnd()) != 0) == Case.bReplaced);
	}
}

// 대응 원본 없음. 원본 replace_all 의 개수·커서·undo·redo·통지를 잰 표(probes/par2_ed-find_probe.out).
TEST_CASE("W5 replace all is one undo step with the original cursors", "[W5-find][WTL-CAP-FI-093][WTL-CAP-TI-008]")
{
	struct S_CASE
	{
		const wchar_t* pText;
		std::size_t nAnchor, nCursor;
		const wchar_t* pFind;
		const wchar_t* pWith;
		std::size_t nCount;
		const wchar_t* pResult;
		std::size_t nResultAnchor, nResultCursor, nUndo, nRedo;
	};
	const S_CASE Cases[] =
	{
		{ L"aa x aa y aa", 0, 0, L"aa", L"bbbb", 3, L"bbbb x bbbb y bbbb", 4, 4, 2, 18 },
		{ L"aa x aa y aa", 2, 2, L"aa", L"bbbb", 3, L"bbbb x bbbb y bbbb", 4, 4, 2, 18 },
		{ L"aa x aa y aa", 5, 5, L"aa", L"bbbb", 3, L"bbbb x bbbb y bbbb", 11, 11, 2, 18 },
		{ L"aa x aa y aa", 6, 6, L"aa", L"bbbb", 3, L"bbbb x bbbb y bbbb", 11, 11, 2, 18 },
		{ L"aa x aa y aa", 7, 7, L"aa", L"bbbb", 3, L"bbbb x bbbb y bbbb", 11, 11, 2, 18 },
		{ L"aa x aa y aa", 12, 12, L"aa", L"bbbb", 3, L"bbbb x bbbb y bbbb", 18, 18, 2, 18 },
		{ L"aa x aa y aa", 1, 11, L"aa", L"b", 3, L"b x b y b", 1, 9, 2, 9 },
		{ L"aa x aa y aa", 11, 1, L"aa", L"b", 3, L"b x b y b", 9, 1, 2, 9 },
		{ L"aa x aa y aa", 6, 6, L"aa", L"", 3, L" x  y ", 3, 3, 2, 6 },
		{ L"aa x aa y aa", 5, 7, L"aa", L"", 3, L" x  y ", 3, 3, 2, 6 },
		{ L"aaaaa", 5, 5, L"aa", L"a", 2, L"aaa", 3, 3, 2, 2 },
		{ L"aaaa", 2, 2, L"aa", L"aaaa", 2, L"aaaaaaaa", 8, 8, 2, 8 },
		// 가운데 일치가 여럿이고 사이 글이 서로 다른 경우다(한 번에 바꾸는 토막).
		{ L"q.q\nq-q q", 4, 4, L"q", L"zz", 5, L"zz.zz\nzz-zz zz", 8, 8, 1, 14 },
		{ L"abc", 1, 1, L"zz", L"Q", 0, L"abc", 1, 1, 0, 0 },
	};
	C_EDITOR Fixture;
	int nRow = 0;
	for (const S_CASE& Case : Cases)
	{
		INFO("row " << nRow++);
		Fixture.Select(Case.pText, Case.nAnchor, Case.nCursor);
		REQUIRE(Fixture.Editor.ReplaceAll(Case.pFind, Case.pWith, false) == Case.nCount);
		REQUIRE(Fixture.Text() == Case.pResult);
		REQUIRE(Fixture.Selection() == std::make_pair(Case.nResultAnchor, Case.nResultCursor));
		if (Case.nCount == 0)
		{
			REQUIRE(Fixture.nChanges == 0);
			REQUIRE(can_undo(Fixture.Hwnd()) == 0);
			continue;
		}
		REQUIRE(Fixture.nChanges == 1);
		REQUIRE(Fixture.Editor.Undo());
		REQUIRE(Fixture.Text() == Case.pText);
		REQUIRE(Fixture.Selection() == std::make_pair(Case.nUndo, Case.nUndo));
		REQUIRE(can_undo(Fixture.Hwnd()) == 0);
		REQUIRE(Fixture.Editor.Redo());
		REQUIRE(Fixture.Text() == Case.pResult);
		REQUIRE(Fixture.Selection() == std::make_pair(Case.nRedo, Case.nRedo));
		REQUIRE(Fixture.nChanges == 3);
	}
}

// 대응 원본 없음. 원본에서 바꾸기 뒤의 타자가 같은 undo 단계에 붙는 것을 잰 값(probe2.out merge).
TEST_CASE("W5 typing after a replacement joins its undo step", "[W5-find][WTL-CAP-TI-008]")
{
	C_EDITOR Fixture;
	Fixture.Load(L"aa x aa");
	REQUIRE(Fixture.Editor.ReplaceAll(L"aa", L"bb", false) == 2);
	Fixture.Editor.SetCursorPosition(7);
	type_text(Fixture.Hwnd(), L"cd");
	REQUIRE(Fixture.Text() == L"bb x bbcd");
	REQUIRE(Fixture.Editor.Undo());
	REQUIRE(Fixture.Text() == L"aa x aa");

	Fixture.Load(L"aa x aa");
	REQUIRE(Fixture.Editor.ReplaceOne(L"aa", L"bb", false));
	type_text(Fixture.Hwnd(), L"cd");
	REQUIRE(Fixture.Text() == L"bbcd x aa");
	REQUIRE(Fixture.Editor.Undo());
	REQUIRE(Fixture.Text() == L"aa x aa");

	// 바꾸기 앞의 타자는 따로 남는다.
	Fixture.Load(L"aa x aa", 7);
	type_text(Fixture.Hwnd(), L"q");
	REQUIRE(Fixture.Editor.ReplaceAll(L"aa", L"bb", false) == 2);
	REQUIRE(Fixture.Editor.Undo());
	REQUIRE(Fixture.Text() == L"aa x aaq");
	REQUIRE(Fixture.Editor.Undo());
	REQUIRE(Fixture.Text() == L"aa x aa");
}

// 대응 원본 없음. 원본 keyPressEvent 의 Esc·F3·Ctrl+F/H 분기(card_editor.py:857).
TEST_CASE("W5 find keys reach the handler and escape collapses at the cursor",
	"[W5-find][WTL-CAP-FI-090][WTL-CAP-FI-094][WTL-CAP-TI-020]")
{
	C_EDITOR Fixture;
	std::vector<E_EDITOR_FIND_COMMAND> Commands;
	Fixture.Editor.SetFindHandler([&](E_EDITOR_FIND_COMMAND _eCommand) { Commands.push_back(_eCommand); });
	Fixture.Load(L"alpha");
	const HWND hEditor = Fixture.Hwnd();
	press(hEditor, VK_F3);
	press(hEditor, VK_F3, KEY_SHIFT);
	press(hEditor, 'F', KEY_CTRL, 0x06);
	press(hEditor, 'H', KEY_CTRL, 0x08);
	REQUIRE(Commands == std::vector<E_EDITOR_FIND_COMMAND>{ E_EDITOR_FIND_COMMAND::Next,
		E_EDITOR_FIND_COMMAND::Previous, E_EDITOR_FIND_COMMAND::Find, E_EDITOR_FIND_COMMAND::Replace });
	REQUIRE(Fixture.Text() == L"alpha");
	Commands.clear();
	press(hEditor, VK_F3, KEY_CTRL);
	press(hEditor, VK_F3, KEY_ALT);
	press(hEditor, 'F', KEY_CTRL | KEY_ALT);
	press(hEditor, 'F');
	REQUIRE(Commands.empty());

	// 거꾸로 만든 선택도 커서 쪽으로 접는다.
	Fixture.Select(L"alpha beta", 8, 3);
	press(hEditor, VK_ESCAPE, 0, 0x1B);
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(3, 3));
	REQUIRE(Fixture.Text() == L"alpha beta");
	REQUIRE(Fixture.nChanges == 0);
}

// 대응 원본 없음. 원본 zoomIn/zoomOut/setFont(_default_font) 분기와 1pt 하한.
TEST_CASE("W5 zoom keys change the font size and ctrl zero restores it", "[W5-find][WTL-CAP-FI-096][WTL-CAP-TI-020]")
{
	C_EDITOR Fixture;
	const HWND hEditor = Fixture.Hwnd();
	C_TEXT_EDITOR& Editor = Fixture.Editor;
	REQUIRE(Editor.FontPointSize() == 11);
	Editor.SetEditorFont(L"", 14);
	REQUIRE(Editor.FontPointSize() == 14);
	press(hEditor, VK_OEM_PLUS, KEY_CTRL);
	REQUIRE(Editor.FontPointSize() == 15);
	press(hEditor, VK_ADD, KEY_CTRL);
	REQUIRE(Editor.FontPointSize() == 16);
	press(hEditor, VK_OEM_PLUS, KEY_CTRL | KEY_SHIFT);
	REQUIRE(Editor.FontPointSize() == 17);
	press(hEditor, VK_OEM_MINUS, KEY_CTRL);
	REQUIRE(Editor.FontPointSize() == 16);
	press(hEditor, VK_SUBTRACT, KEY_CTRL);
	REQUIRE(Editor.FontPointSize() == 15);
	press(hEditor, VK_OEM_MINUS, KEY_CTRL | KEY_SHIFT);
	REQUIRE(Editor.FontPointSize() == 15);
	press(hEditor, '0', KEY_CTRL);
	REQUIRE(Editor.FontPointSize() == 14);
	press(hEditor, VK_ADD, KEY_CTRL);
	press(hEditor, VK_NUMPAD0, KEY_CTRL);
	REQUIRE(Editor.FontPointSize() == 14);
	Editor.SetEditorFont(L"", 2);
	for (int i = 0; i < 3; ++i) { press(hEditor, VK_OEM_MINUS, KEY_CTRL); }
	REQUIRE(Editor.FontPointSize() == 1);
	Editor.ResetZoom();
	REQUIRE(Editor.FontPointSize() == 2);
	REQUIRE(Fixture.nChanges == 0);
}

// 대응 원본 없음. 원본 서식·보기 변경은 textChanged 도 undo 단계도 만들지 않는다.
TEST_CASE("W5 view changes notify nothing and create no undo step", "[W5-find][WTL-CAP-FI-028][WTL-CAP-FI-096]")
{
	C_EDITOR Fixture(true);
	C_TEXT_EDITOR& Editor = Fixture.Editor;
	Fixture.Load(L"alpha\nbeta", 3);
	Editor.SetWrap(false);
	Editor.Zoom(1);
	Editor.Zoom(-1);
	Editor.SetEditorFont(L"Consolas", 14);
	REQUIRE(Editor.SetLineSpacing(1.5));
	Editor.ResetZoom();
	Editor.SetWrap(true);
	REQUIRE(Editor.FontFamily() == L"Consolas");
	REQUIRE(Editor.FontPointSize() == 14);
	REQUIRE(Fixture.nChanges == 0);
	REQUIRE(can_undo(Fixture.Hwnd()) == 0);
	REQUIRE(Fixture.Text() == L"alpha\nbeta");
	REQUIRE(Editor.CursorPosition() == 3);
}

// 대응 원본 없음. 원본 apply_line_spacing(비례 줄 높이, 0 이하는 거부). 화면 적용은 승인된 차이다.
TEST_CASE("W5 line spacing scales the line pitch on screen", "[W5-find][WTL-CAP-RE-017]")
{
	C_EDITOR Fixture(true);
	C_TEXT_EDITOR& Editor = Fixture.Editor;
	Fixture.Load(L"a\nb\nc", 0);
	const float fLine = Editor.LineHeightDip();
	const int nPitch = Fixture.Point(4).y - Fixture.Point(0).y;
	REQUIRE(Editor.SetLineSpacing(2.0));
	REQUIRE(Editor.LineHeightDip() == Catch::Approx(fLine * 2.0f));
	const int nWide = Fixture.Point(4).y - Fixture.Point(0).y;
	REQUIRE(std::abs(nWide - nPitch * 2) <= 2);
	REQUIRE_FALSE(Editor.SetLineSpacing(0.0));
	REQUIRE_FALSE(Editor.SetLineSpacing(-1.0));
	REQUIRE_FALSE(Editor.SetLineSpacing(std::numeric_limits<double>::quiet_NaN()));
	REQUIRE(Editor.LineHeightDip() == Catch::Approx(fLine * 2.0f));
	REQUIRE(Editor.SetLineSpacing(1.0));
	REQUIRE(Fixture.Point(4).y - Fixture.Point(0).y == nPitch);
}

// 대응 원본 없음. 원본 set_wrap_visible 과 측정 wrap/nowrap(probe.out: 커서를 따라 가로 스크롤).
TEST_CASE("W5 wrap off scrolls sideways and wrap on folds again", "[W5-find][WTL-CAP-FI-028]")
{
	C_EDITOR Fixture(true);
	C_TEXT_EDITOR& Editor = Fixture.Editor;
	const std::wstring sLong(300, L'w');
	Fixture.Load(sLong, 300);
	REQUIRE(Editor.VisualLineCount() > 1);
	REQUIRE_FALSE(Fixture.HasHorizontalBar());
	Editor.SetWrap(false);
	REQUIRE(Editor.VisualLineCount() == 1);
	REQUIRE(Fixture.HasHorizontalBar());
	const float fEnd = Editor.HorizontalOffsetDip();
	REQUIRE(fEnd > 0.0f);
	const POINT Caret = Fixture.Point(300);
	REQUIRE(Caret.x > 0);
	REQUIRE(Caret.x < Fixture.Client().cx);
	REQUIRE(Editor.PositionFromPoint(Fixture.Point(290)) == 290);

	Fixture.HScroll(SB_LEFT);
	REQUIRE(Editor.HorizontalOffsetDip() == 0.0f);
	Fixture.HScroll(SB_LINERIGHT);
	REQUIRE(Editor.HorizontalOffsetDip() == Catch::Approx(20.0f));
	::SendMessageW(Fixture.Hwnd(), WM_MOUSEHWHEEL, MAKEWPARAM(0, WHEEL_DELTA), 0);
	REQUIRE(Editor.HorizontalOffsetDip() == Catch::Approx(80.0f));
	Fixture.HScroll(SB_PAGELEFT);
	REQUIRE(Editor.HorizontalOffsetDip() == 0.0f);
	Fixture.HScroll(SB_RIGHT);
	REQUIRE(Editor.HorizontalOffsetDip() >= fEnd);

	press(Fixture.Hwnd(), VK_HOME);
	REQUIRE(Editor.HorizontalOffsetDip() == 0.0f);
	press(Fixture.Hwnd(), VK_END);
	REQUIRE(Editor.HorizontalOffsetDip() > 0.0f);

	Editor.SetWrap(true);
	REQUIRE(Editor.HorizontalOffsetDip() == 0.0f);
	REQUIRE_FALSE(Fixture.HasHorizontalBar());
	REQUIRE(Editor.VisualLineCount() > 1);
}

// 대응 원본 없음. 가로 스크롤은 그려지는 글도 옮긴다.
TEST_CASE("W5 horizontal scrolling moves the drawn text", "[W5-find][WTL-CAP-FI-028]")
{
	C_EDITOR Fixture(true);
	Fixture.Load(std::wstring(20, L'W') + std::wstring(400, L' '), 0);
	Fixture.Editor.SetWrap(false);
	const std::size_t nStart = ink(Fixture);
	Fixture.HScroll(SB_RIGHT);
	REQUIRE(Fixture.Editor.HorizontalOffsetDip() > 0.0f);
	REQUIRE(ink(Fixture) * 4 < nStart);
}

// 대응 원본 없음. 측정 probe3.out: 전체 바꾸기·선택 일치 바꾸기·확대는 화면을 두고 찾기는 따라간다.
TEST_CASE("W5 replacing keeps the view and finding follows the match",
	"[W5-find][WTL-CAP-FI-090][WTL-CAP-FI-092][WTL-CAP-FI-093]")
{
	C_EDITOR Fixture(true);
	C_TEXT_EDITOR& Editor = Fixture.Editor;
	std::wstring sText;
	for (int i = 0; i < 100; ++i) { sText += L"aa\n"; }
	Fixture.Load(sText, 0);
	for (int i = 0; i < 4; ++i) { Fixture.VScroll(SB_PAGEDOWN); }
	const std::size_t nTop = Editor.FirstVisibleLine();
	REQUIRE(nTop > 10);
	REQUIRE(Editor.ReplaceAll(L"aa", L"bb", false) == 100);
	REQUIRE(Editor.FirstVisibleLine() == nTop);
	Editor.Zoom(1);
	REQUIRE(Editor.FirstVisibleLine() == nTop);

	Fixture.Load(sText, 0);
	REQUIRE(Editor.FindText(L"aa", false, false));
	for (int i = 0; i < 4; ++i) { Fixture.VScroll(SB_PAGEDOWN); }
	const std::size_t nAway = Editor.FirstVisibleLine();
	REQUIRE(nAway > 10);
	REQUIRE(Editor.ReplaceOne(L"aa", L"cc", false));
	REQUIRE(Editor.FirstVisibleLine() == nAway);
	// 선택이 일치가 아니면 먼저 찾고, 찾기는 일치를 보이게 옮긴다.
	REQUIRE(Editor.ReplaceOne(L"aa", L"cc", false));
	REQUIRE(Editor.FirstVisibleLine() <= 1);
	// 줄 바꿈 전환은 커서를 따라간다.
	for (int i = 0; i < 4; ++i) { Fixture.VScroll(SB_PAGEDOWN); }
	Editor.SetWrap(false);
	REQUIRE(Editor.FirstVisibleLine() <= 1);
}

// 대응 원본 없음. 원본이 쓰는 Qt 표준 메뉴의 항목·순서·글·활성 상태(probe.out menu).
TEST_CASE("W5 editor context menu has the standard items and states", "[W5-find][WTL-CAP-TI-020]")
{
	C_EDITOR Fixture(true);
	C_TEXT_EDITOR& Editor = Fixture.Editor;
	std::vector<S_ITEM> Items;
	UINT nChoice = 0;
	POINT Where{};
	int nCalls = 0;
	Editor.SetContextMenuExecutor([&](HMENU _hMenu, POINT _Screen)
		{
			Items = read_menu(_hMenu);
			Where = _Screen;
			++nCalls;
			return(nChoice);
		});
	const auto open = [&](UINT _nChoice = 0)
	{
		nChoice = _nChoice;
		POINT Screen{ 20, 20 };
		::ClientToScreen(Fixture.Hwnd(), &Screen);
		::SendMessageW(Fixture.Hwnd(), WM_CONTEXTMENU, reinterpret_cast<WPARAM>(Fixture.Hwnd()),
			MAKELPARAM(Screen.x, Screen.y));
	};
	// 순서: 실행 취소, 다시 실행, 선, 잘라내기, 복사, 붙여넣기, 삭제, 선, 모두 선택.
	const auto states = [&]()
	{
		std::string Result;
		for (const S_ITEM& Item : Items) { Result += Item.sText == L"---" ? '-' : (Item.bEnabled ? '1' : '0'); }
		return(Result);
	};

	set_clipboard_text(Fixture.Host(), L"");
	Fixture.Load(L"");
	open();
	REQUIRE(nCalls == 1);
	std::vector<std::wstring> Texts;
	for (const S_ITEM& Item : Items) { Texts.push_back(Item.sText); }
	REQUIRE(Texts == std::vector<std::wstring>{ L"&Undo\tCtrl+Z", L"&Redo\tCtrl+Y", L"---", L"Cu&t\tCtrl+X",
		L"&Copy\tCtrl+C", L"&Paste\tCtrl+V", L"Delete", L"---", L"Select All\tCtrl+A" });
	REQUIRE(states() == "00-0000-0");
	set_clipboard_text(Fixture.Host(), L"zz");
	open();
	REQUIRE(states() == "00-0010-0");
	Fixture.Select(L"abc", 0, 2);
	open();
	REQUIRE(states() == "00-1111-1");

	open(EDITOR_MENU_SELECT_ALL);
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(0, 3));
	open(EDITOR_MENU_COPY);
	REQUIRE(clipboard_text(Fixture.Host()) == L"abc");
	open(EDITOR_MENU_CUT);
	REQUIRE(Fixture.Text() == L"");
	open(EDITOR_MENU_PASTE);
	REQUIRE(Fixture.Text() == L"abc");
	Editor.SelectAll();
	open(EDITOR_MENU_DELETE);
	REQUIRE(Fixture.Text() == L"");
	open(EDITOR_MENU_UNDO);
	REQUIRE(Fixture.Text() == L"abc");
	open();
	REQUIRE(states().substr(0, 2) == "11");
	open(EDITOR_MENU_REDO);
	REQUIRE(Fixture.Text() == L"");

	// 키보드 메뉴 키는 커서 자리에 띄운다.
	Fixture.Load(L"abc", 3);
	POINT Caret = Fixture.Point(3);
	::ClientToScreen(Fixture.Hwnd(), &Caret);
	::SendMessageW(Fixture.Hwnd(), WM_CONTEXTMENU, reinterpret_cast<WPARAM>(Fixture.Hwnd()), -1);
	REQUIRE(Where.x == Caret.x);
	REQUIRE(Where.y == Caret.y);
	// 본문 밖(테두리·스크롤 막대)은 편집기 메뉴가 아니다.
	const int nBefore = nCalls;
	POINT Border{ -1, -1 };
	::ClientToScreen(Fixture.Hwnd(), &Border);
	::SendMessageW(Fixture.Hwnd(), WM_CONTEXTMENU, reinterpret_cast<WPARAM>(Fixture.Hwnd()),
		MAKELPARAM(Border.x, Border.y));
	REQUIRE(nCalls == nBefore);
	// 실행기가 없으면 메뉴를 만들지 않고 돌아온다.
	Editor.SetContextMenuExecutor({});
	::SendMessageW(Fixture.Hwnd(), WM_CONTEXTMENU, reinterpret_cast<WPARAM>(Fixture.Hwnd()), -1);
	REQUIRE(nCalls == nBefore);
}

// 대응 원본 없음. 원본 FindReplaceBar.show_find 의 모드·포커스·배치(card_editor.py:1402, probe2.out).
TEST_CASE("W5 find bar modes focus and layout", "[W5-find][WTL-CAP-FI-090][WTL-CAP-FI-092]")
{
	C_FIND_PAGE Fixture;
	Fixture.Attach(L"alpha beta alpha");
	REQUIRE_FALSE(::IsWindowVisible(Fixture.Bar()));
	REQUIRE(Fixture.EditorTop() == 0);
	Fixture.Page().ShowFind(false);
	REQUIRE(::IsWindowVisible(Fixture.Find()));
	REQUIRE_FALSE(::IsWindowVisible(Fixture.Replace()));
	REQUIRE(::GetFocus() == Fixture.Find());
	RECT Bar{};
	::GetWindowRect(Fixture.Bar(), &Bar);
	REQUIRE(Fixture.EditorTop() >= Bar.bottom - Bar.top);
	::SetWindowTextW(Fixture.Find(), L"alpha");
	::SetFocus(Fixture.Hwnd());
	Fixture.Page().ShowFind(true);
	REQUIRE(::IsWindowVisible(Fixture.Replace()));
	REQUIRE(::GetFocus() == Fixture.Find());
	DWORD nStart = 9;
	DWORD nEnd = 9;
	::SendMessageW(Fixture.Find(), EM_GETSEL, reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd));
	REQUIRE(nStart == 0);
	REQUIRE(nEnd == 5);
	// 빈 검색어의 F3 는 마지막 모드로 막대를 연다.
	::SetWindowTextW(Fixture.Find(), L"");
	::SetFocus(Fixture.Hwnd());
	press(Fixture.Hwnd(), VK_F3);
	REQUIRE(::GetFocus() == Fixture.Find());
	REQUIRE(::IsWindowVisible(Fixture.Replace()));
	// Ctrl+F·Ctrl+H 는 편집면에서도 모드를 바꾼다.
	press(Fixture.Hwnd(), 'F', KEY_CTRL, 0x06);
	REQUIRE_FALSE(::IsWindowVisible(Fixture.Replace()));
	press(Fixture.Hwnd(), 'H', KEY_CTRL, 0x08);
	REQUIRE(::IsWindowVisible(Fixture.Replace()));
}

// 대응 원본 없음. 원본 막대의 단추·Enter·대/소문자 연결(card_editor.py:1402).
TEST_CASE("W5 find bar buttons enter and case option", "[W5-find][WTL-CAP-FI-090][WTL-CAP-FI-092][WTL-CAP-FI-093]")
{
	C_FIND_PAGE Fixture;
	Fixture.Attach(L"alpha beta alpha");
	Fixture.Editor().SetCursorPosition(0);
	Fixture.Page().ShowFind(true);
	::SetWindowTextW(Fixture.Find(), L"ALPHA");
	::SetWindowTextW(Fixture.Replace(), L"B");
	Fixture.Click(C_FIND_BAR::CONTROL_NEXT);
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(0, 5));
	::SendMessageW(Fixture.BarControl(C_FIND_BAR::CONTROL_CASE), BM_SETCHECK, BST_CHECKED, 0);
	Fixture.Click(C_FIND_BAR::CONTROL_NEXT);
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(0, 0));
	::SendMessageW(Fixture.BarControl(C_FIND_BAR::CONTROL_CASE), BM_SETCHECK, BST_UNCHECKED, 0);

	press(Fixture.Find(), VK_RETURN, 0, L'\r');
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(0, 5));
	press(Fixture.Find(), VK_RETURN, KEY_SHIFT, L'\r');
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(11, 16));
	REQUIRE(window_text(Fixture.Find()) == L"ALPHA");
	Fixture.Click(C_FIND_BAR::CONTROL_PREVIOUS);
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(0, 5));
	// 바꾸기 입력의 Enter 는 아무것도 하지 않는다.
	press(Fixture.Replace(), VK_RETURN, 0, L'\r');
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(0, 5));
	REQUIRE(Fixture.Editor().PlainText() == L"alpha beta alpha");
	// 단추 위의 F3 도 다음 찾기다.
	press(Fixture.BarControl(C_FIND_BAR::CONTROL_PREVIOUS), VK_F3);
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(11, 16));

	Fixture.Click(C_FIND_BAR::CONTROL_REPLACE);
	REQUIRE(Fixture.Editor().PlainText() == L"alpha beta B");
	Fixture.Click(C_FIND_BAR::CONTROL_REPLACE_ALL);
	REQUIRE(Fixture.Editor().PlainText() == L"B beta B");
	// 고전 EDIT 에 없는 Ctrl+A 는 전체 선택이고 글자를 넣지 않는다.
	::SendMessageW(Fixture.Find(), EM_SETSEL, 2, 2);
	press(Fixture.Find(), 'A', KEY_CTRL, 0x01);
	DWORD nStart = 9;
	DWORD nEnd = 9;
	::SendMessageW(Fixture.Find(), EM_GETSEL, reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd));
	REQUIRE(nStart == 0);
	REQUIRE(nEnd == 5);
	REQUIRE(window_text(Fixture.Find()) == L"ALPHA");
}

// 대응 원본 없음. 원본 닫기 단추는 눌러도 포커스를 뺏지 않고, 막대를 숨기면 편집면으로 간다(probe2.out close).
TEST_CASE("W5 find bar close returns focus to where the user was", "[W5-find][WTL-CAP-FI-090]")
{
	C_FIND_PAGE Fixture;
	Fixture.Attach(L"alpha");
	const HWND hOther = ::CreateWindowExW(0, L"BUTTON", L"other", WS_CHILD | WS_VISIBLE,
		0, 0, 40, 20, Fixture.ListHost(), nullptr, ::GetModuleHandleW(nullptr), nullptr);
	REQUIRE(hOther != nullptr);
	for (const HWND hFrom : { Fixture.Find(), Fixture.Hwnd(), hOther })
	{
		Fixture.Page().ShowFind(false);
		::SetFocus(hFrom);
		Fixture.Click(C_FIND_BAR::CONTROL_CLOSE);
		REQUIRE_FALSE(::IsWindowVisible(Fixture.Bar()));
		REQUIRE(Fixture.EditorTop() == 0);
		REQUIRE(::GetFocus() == (hFrom == hOther ? hOther : Fixture.Hwnd()));
	}
	// 단추가 포커스를 받은 경우(실제 클릭)에도 같다.
	for (const HWND hFrom : { Fixture.Find(), Fixture.Hwnd(), hOther })
	{
		Fixture.Page().ShowFind(false);
		::SetFocus(hFrom);
		const HWND hClose = Fixture.BarControl(C_FIND_BAR::CONTROL_CLOSE);
		::SetFocus(hClose);
		::SendMessageW(Fixture.Bar(), WM_COMMAND, MAKEWPARAM(C_FIND_BAR::CONTROL_CLOSE, BN_CLICKED),
			reinterpret_cast<LPARAM>(hClose));
		REQUIRE_FALSE(::IsWindowVisible(Fixture.Bar()));
		REQUIRE(::GetFocus() == (hFrom == hOther ? hOther : Fixture.Hwnd()));
	}
}

// 대응 원본 없음. 원본 막대의 Tab 순서(probe2.out tab): 입력, 상자, 단추, 편집면.
TEST_CASE("W5 find bar tab order ends in the editor", "[W5-find][WTL-CAP-FI-090]")
{
	C_FIND_PAGE Fixture;
	Fixture.Attach(L"alpha");
	Fixture.Page().ShowFind(true);
	::SetWindowTextW(Fixture.Replace(), L"rr");
	const std::vector<HWND> Expected{ Fixture.Replace(), Fixture.BarControl(C_FIND_BAR::CONTROL_CASE),
		Fixture.BarControl(C_FIND_BAR::CONTROL_PREVIOUS), Fixture.BarControl(C_FIND_BAR::CONTROL_NEXT),
		Fixture.BarControl(C_FIND_BAR::CONTROL_REPLACE), Fixture.BarControl(C_FIND_BAR::CONTROL_REPLACE_ALL),
		Fixture.BarControl(C_FIND_BAR::CONTROL_CLOSE), Fixture.Hwnd() };
	std::vector<HWND> Visited;
	for (std::size_t i = 0; i < Expected.size(); ++i)
	{
		press(::GetFocus(), VK_TAB, 0, L'\t');
		Visited.push_back(::GetFocus());
		if (i == 0)
		{
			DWORD nStart = 9;
			DWORD nEnd = 9;
			::SendMessageW(Fixture.Replace(), EM_GETSEL,
				reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd));
			REQUIRE(nStart == 0);
			REQUIRE(nEnd == 2);
		}
	}
	REQUIRE(Visited == Expected);
	REQUIRE(window_text(Fixture.Replace()) == L"rr");
	Fixture.Page().ShowFind(false);
	press(Fixture.Find(), VK_TAB, 0, L'\t');
	REQUIRE(::GetFocus() == Fixture.BarControl(C_FIND_BAR::CONTROL_CASE));
	press(::GetFocus(), VK_TAB, KEY_SHIFT);
	REQUIRE(::GetFocus() == Fixture.Find());
}

// 대응 원본 없음. 원본 apply_settings 의 편집면 몫과 셸이 건 메뉴 실행기의 전달.
TEST_CASE("W5 page forwards display settings and the menu executor", "[W5-find][WTL-CAP-RE-017][WTL-CAP-FI-096]")
{
	C_FIND_PAGE Fixture;
	Fixture.Attach(L"alpha");
	const auto Before = Fixture.Session();
	REQUIRE(Before);
	Fixture.Page().SetEditorDisplaySettings(L"Consolas", 14, 1.5);
	C_TEXT_EDITOR& Editor = Fixture.Editor();
	REQUIRE(Editor.FontFamily() == L"Consolas");
	REQUIRE(Editor.FontPointSize() == 14);
	REQUIRE(Editor.LineHeightDip() == Catch::Approx(std::ceil(14.0f * 96.0f / 72.0f * 4.0f / 3.0f) * 1.5f));
	Editor.Zoom(3);
	press(Fixture.Hwnd(), '0', KEY_CTRL);
	REQUIRE(Editor.FontPointSize() == 14);
	REQUIRE(Editor.PlainText() == L"alpha");
	REQUIRE(Fixture.CardCount() == 1);
	REQUIRE(Fixture.Session()->sText == Before->sText);
	int nCalls = 0;
	Fixture.Page().SetContextMenuExecutor([&](HMENU, POINT) { ++nCalls; return(0u); });
	::SendMessageW(Fixture.Hwnd(), WM_CONTEXTMENU, reinterpret_cast<WPARAM>(Fixture.Hwnd()), -1);
	REQUIRE(nCalls == 1);
}

namespace
{
	void press_left(HWND _hWnd, POINT _At, UINT _nMessage)
	{
		::SendMessageW(_hWnd, _nMessage, _nMessage == WM_LBUTTONUP ? 0 : MK_LBUTTON, MAKELPARAM(_At.x, _At.y));
	}

	void move_held(HWND _hWnd, POINT _At)
	{
		::SendMessageW(_hWnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(_At.x, _At.y));
	}

	bool stays(C_TEXT_EDITOR& _Editor, float _fScroll)
	{
		return(!pynote::harness::wait_until([&_Editor, _fScroll]()
			{
				pynote::harness::drain_messages();
				return(_Editor.HorizontalOffsetDip() != _fScroll);
			}, std::chrono::milliseconds(250)));
	}

	// 화면 x 가 [_nFrom, _nTo) 에 드는 첫 위치다.
	std::size_t position_in(C_EDITOR& _Editor, int _nFrom, int _nTo)
	{
		for (std::size_t i = 0; i <= _Editor.Editor.PlainText().size(); ++i)
		{
			const int nX = _Editor.Point(i).x;
			if (nX >= _nFrom && nX < _nTo) { return(i); }
		}
		FAIL("화면 안에 그런 위치가 없다");
		return(0);
	}

	// 커서 자리 _nAt 의 x 가 클라이언트 폭보다 1px 넓어지게 창을 줄인다. 오른쪽 끝을 누르면 그 자리다.
	void put_just_outside(C_EDITOR& _Editor, std::size_t _nAt)
	{
		const float fScroll = _Editor.Editor.HorizontalOffsetDip();
		const int nShrink = _Editor.Client().cx - (_Editor.Point(_nAt).x - 1);
		RECT Window{};
		REQUIRE(::GetWindowRect(_Editor.Hwnd(), &Window) != FALSE);
		REQUIRE(::SetWindowPos(_Editor.Hwnd(), nullptr, 0, 0, Window.right - Window.left - nShrink,
			Window.bottom - Window.top, SWP_NOMOVE | SWP_NOZORDER) != FALSE);
		REQUIRE(_Editor.Editor.HorizontalOffsetDip() == fScroll);
		REQUIRE(_Editor.Point(_nAt).x == _Editor.Client().cx + 1);
	}
}

// 대응 원본 없음. 원본 replace_all 을 잰 값(probes/par2_edfix-a_probe.py f1): U+FEFF 가 일치 뒤나 바꿀 글 앞에 있다.
TEST_CASE("W5 replace all keeps a byte order mark after a match and at the head of the replacement", "[W5-find][WTL-CAP-FI-093]")
{
	struct S_CASE
	{
		const wchar_t* pText;
		const wchar_t* pWith;
		std::size_t nCount;
		const wchar_t* pResult;
		std::size_t nRedo;
	};
	const S_CASE Cases[] =
	{
		{ L"1,2,\uFEFF3,4,5", L"", 4, L"12\uFEFF345", 5 },
		{ L"1,2,3,4,5", L"\uFEFF\uFEFF\uFEFF", 4, L"1\uFEFF\uFEFF2\uFEFF\uFEFF3\uFEFF\uFEFF4\uFEFF\uFEFF5", 12 },
		{ L"1,2,3,4", L"\uFEFF\uFEFF;", 3, L"1\uFEFF;2\uFEFF;3\uFEFF;4", 9 },
	};
	C_EDITOR Fixture;
	int nRow = 0;
	for (const S_CASE& Case : Cases)
	{
		INFO("row " << nRow++);
		Fixture.Load(Case.pText, 0);
		REQUIRE(Fixture.Editor.ReplaceAll(L",", Case.pWith, false) == Case.nCount);
		CHECK(Fixture.Text() == Case.pResult);
		REQUIRE(Fixture.Editor.Undo());
		CHECK(Fixture.Text() == Case.pText);
		REQUIRE(Fixture.Editor.Redo());
		CHECK(Fixture.Text() == Case.pResult);
		CHECK(Fixture.Selection() == std::make_pair(Case.nRedo, Case.nRedo));
	}
}

// 대응 원본 없음. 원본은 새 커서(0)에서 편집 묶음을 연다(probes/par2_edfix-a_probe.py f8, probe4.py).
TEST_CASE("W5 undoing a replace all puts the cursor at the start when the first match is further on",
	"[W5-find][WTL-CAP-FI-093][WTL-CAP-TI-008]")
{
	struct S_CASE
	{
		const wchar_t* pText;
		const wchar_t* pFind;
		const wchar_t* pWith;
		const wchar_t* pResult;
		std::size_t nRedo;
	};
	const S_CASE Cases[] =
	{
		{ L"xx aa yy aa zz", L"aa", L"b", L"xx b yy b zz", 9 },
		{ L"xaaaa", L"aa", L"", L"x", 1 },
		{ L"\n\naa", L"aa", L"", L"\n\n", 2 },
	};
	C_EDITOR Fixture;
	int nRow = 0;
	for (const S_CASE& Case : Cases)
	{
		INFO("row " << nRow++);
		Fixture.Load(Case.pText, std::wstring_view(Case.pText).size());
		REQUIRE(Fixture.Editor.ReplaceAll(Case.pFind, Case.pWith, false) > 0);
		REQUIRE(Fixture.Text() == Case.pResult);
		REQUIRE(Fixture.Editor.Undo());
		CHECK(Fixture.Text() == Case.pText);
		CHECK(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(0, 0));
		REQUIRE(Fixture.Editor.Redo());
		CHECK(Fixture.Selection() == std::make_pair(Case.nRedo, Case.nRedo));
	}

	// 뒤이은 타자가 붙어도 커서 자리는 남는다.
	Fixture.Load(L"x aa y aa", 0);
	REQUIRE(Fixture.Editor.ReplaceAll(L"aa", L"bb", false) == 2);
	Fixture.Editor.SetCursorPosition(9);
	type_text(Fixture.Hwnd(), L"cd");
	REQUIRE(Fixture.Editor.Undo());
	REQUIRE(Fixture.Text() == L"x aa y aa");
	REQUIRE(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(0, 0));
}

// 대응 원본 없음. 원본은 맞붙은 일치를 지우기만 하면 한 명령으로 합친다(probes/par2_edfix-a_probe.py f8).
TEST_CASE("W5 undoing a replace all that only deletes puts the cursor after the adjacent matches",
	"[W5-find][WTL-CAP-FI-093][WTL-CAP-TI-008]")
{
	struct S_CASE
	{
		const wchar_t* pText;
		const wchar_t* pFind;
		const wchar_t* pWith;
		std::size_t nCount;
		const wchar_t* pResult;
		std::size_t nUndo, nRedo;
	};
	const S_CASE Cases[] =
	{
		{ L"aaaa", L"aa", L"", 2, L"", 4, 0 },
		{ L"aaaaaa b aa", L"aa", L"", 4, L" b ", 6, 3 },
		{ L"aaaa", L"aa", L"\uFEFF", 2, L"", 4, 0 },
		{ L"kk\uFF21", L"k", L"", 2, L"\uFF21", 2, 0 },
		{ L"aa\naa", L"aa", L"", 2, L"\n", 2, 1 },
		{ L"k k", L"k", L"", 2, L" ", 1, 1 },
		{ L"aaaa", L"aa", L"c", 2, L"cc", 2, 2 },
	};
	C_EDITOR Fixture;
	int nRow = 0;
	for (const S_CASE& Case : Cases)
	{
		INFO("row " << nRow++);
		Fixture.Load(Case.pText, 0);
		REQUIRE(Fixture.Editor.ReplaceAll(Case.pFind, Case.pWith, false) == Case.nCount);
		REQUIRE(Fixture.Text() == Case.pResult);
		REQUIRE(Fixture.Editor.Undo());
		CHECK(Fixture.Text() == Case.pText);
		CHECK(Fixture.Selection() == std::make_pair(Case.nUndo, Case.nUndo));
		REQUIRE(Fixture.Editor.Redo());
		CHECK(Fixture.Text() == Case.pResult);
		CHECK(Fixture.Selection() == std::make_pair(Case.nRedo, Case.nRedo));
	}
}

// 대응 원본 없음. 원본 ensureCursorVisible 은 화면 안의 커서를 두고, 밖이면 가운데에 둔다(probe.py f2).
TEST_CASE("W5 a visible caret does not move the view and a hidden one is centred when wrap is off",
	"[W5-find][WTL-CAP-FI-028]")
{
	C_EDITOR Fixture(true);
	C_TEXT_EDITOR& Editor = Fixture.Editor;
	Fixture.Load(std::wstring(300, L'w'), 0);
	Editor.SetWrap(false);
	for (int i = 0; i < 30; ++i) { Fixture.HScroll(SB_LINERIGHT); }
	const float fScroll = Editor.HorizontalOffsetDip();
	REQUIRE(fScroll == Catch::Approx(600.0f));
	const SIZE Client = Fixture.Client();
	const int nInset = ::MulDiv(16, static_cast<int>(::GetDpiForWindow(Fixture.Hwnd())), 96);
	// 좌우 여백 안이지만 화면에 보이는 자리를 눌러도 화면과 선택이 그대로다.
	const std::size_t nRight = position_in(Fixture, Client.cx - nInset, Client.cx - 1);
	const std::size_t nLeft = position_in(Fixture, 1, nInset);
	for (const std::size_t nAt : { nRight, nLeft })
	{
		INFO("위치 " << nAt);
		const POINT Point = Fixture.Point(nAt);
		press_left(Fixture.Hwnd(), Point, WM_LBUTTONDOWN);
		for (int i = 0; i < 5; ++i) { move_held(Fixture.Hwnd(), Point); }
		CHECK(Editor.HorizontalOffsetDip() == fScroll);
		CHECK(Fixture.Selection() == std::make_pair(nAt, nAt));
		press_left(Fixture.Hwnd(), Point, WM_LBUTTONUP);
	}

	// 키로 오른쪽 끝을 넘으면 그때 커서를 가운데에 둔다.
	Editor.SetCursorPosition(nRight);
	REQUIRE(Editor.HorizontalOffsetDip() == fScroll);
	while (Fixture.Point(Editor.CursorPosition() + 1).x < Client.cx)
	{
		press(Fixture.Hwnd(), VK_RIGHT);
		REQUIRE(Editor.HorizontalOffsetDip() == fScroll);
	}
	press(Fixture.Hwnd(), VK_RIGHT);
	CHECK(std::abs(Fixture.Point(Editor.CursorPosition()).x - Client.cx / 2) <= 2);
}

// 대응 원본 없음. 원본은 누름만 커서를 보이게 하고 끌기·두 번 누름·선택 안 놓기는 화면을 둔다(probe2.py, probe3.py).
TEST_CASE("W5 a press shows a hidden caret but selecting with the mouse does not move the view when wrap is off",
	"[W5-find][WTL-CAP-FI-028]")
{
	C_EDITOR Fixture(true);
	C_TEXT_EDITOR& Editor = Fixture.Editor;
	Fixture.Load(std::wstring(300, L'w'), 0);
	Editor.SetWrap(false);
	for (int i = 0; i < 30; ++i) { Fixture.HScroll(SB_LINERIGHT); }
	const float fScroll = Editor.HorizontalOffsetDip();
	const std::size_t nAt = position_in(Fixture, 300, 340);
	put_just_outside(Fixture, nAt);
	const HWND hEditor = Fixture.Hwnd();
	const int nY = Fixture.Point(nAt).y;
	const POINT Edge{ Fixture.Client().cx - 1, nY };
	const POINT Inner{ 100, nY };

	press_left(hEditor, Inner, WM_LBUTTONDOWN);
	const std::size_t nStart = Editor.CursorPosition();
	move_held(hEditor, Edge);
	CHECK(Fixture.Selection() == std::make_pair(nStart, nAt));
	CHECK(Editor.HorizontalOffsetDip() == fScroll);
	press_left(hEditor, Edge, WM_LBUTTONUP);
	CHECK(Editor.HorizontalOffsetDip() == fScroll);

	press_left(hEditor, Inner, WM_LBUTTONDBLCLK);
	CHECK(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(0, 300));
	CHECK(Editor.HorizontalOffsetDip() == fScroll);
	press_left(hEditor, Inner, WM_LBUTTONUP);

	// 선택 안을 눌렀다 놓으면 접히고 화면은 그대로다.
	press_left(hEditor, Edge, WM_LBUTTONDOWN);
	press_left(hEditor, Edge, WM_LBUTTONUP);
	CHECK(Fixture.Selection() == std::make_pair(nAt, nAt));
	CHECK(Editor.HorizontalOffsetDip() == fScroll);

	// 선택이 없는 누름은 가려진 커서를 가운데로 데려온다.
	press_left(hEditor, Edge, WM_LBUTTONDOWN);
	CHECK(Editor.HorizontalOffsetDip() != fScroll);
	CHECK(std::abs(Fixture.Point(nAt).x - Fixture.Client().cx / 2) <= 2);
	press_left(hEditor, Edge, WM_LBUTTONUP);
}

// 대응 원본 없음. 원본 QPlainTextEdit.find 뒤의 가로 위치(probes/par2_edfix-a_probe.py f6): 커서가 가운데다.
TEST_CASE("W5 a match found off screen is centred when wrap is off", "[W5-find][WTL-CAP-FI-090][WTL-CAP-FI-028]")
{
	C_EDITOR Fixture(true);
	C_TEXT_EDITOR& Editor = Fixture.Editor;
	const std::wstring sText = std::wstring(100, L'w') + L"needle" + std::wstring(150, L'w') + L"needle"
		+ std::wstring(50, L'w');
	Fixture.Load(sText, 0);
	Editor.SetWrap(false);
	const SIZE Client = Fixture.Client();
	// 앞으로 두 번, 왼쪽으로 벗어난 앞 일치로 되돌아온다.
	for (const bool bBackwards : { false, false, true })
	{
		REQUIRE(Editor.FindText(L"needle", bBackwards, false));
		CHECK(Fixture.Point(Editor.Anchor()).x >= 0);
		CHECK(std::abs(Fixture.Point(Editor.CursorPosition()).x - Client.cx / 2) <= 2);
	}
	REQUIRE(Editor.Anchor() == 100);
	// 이미 보이는 일치는 화면을 두고 고른다.
	const float fScroll = Editor.HorizontalOffsetDip();
	REQUIRE(Editor.FindText(L"w", false, false));
	REQUIRE(Editor.HorizontalOffsetDip() == fScroll);
}

// 대응 원본 없음. 원본 QPlainTextEdit 는 화면 밖으로 끌어 둔 동안 좌우로도 밀고, 놓을 때 커서를 보인다(probe.py f7).
TEST_CASE("W5 a selection held outside a side edge keeps scrolling sideways when wrap is off",
	"[W5-find][WTL-CAP-FI-028]")
{
	C_EDITOR Fixture(true);
	C_TEXT_EDITOR& Editor = Fixture.Editor;
	Fixture.Load(std::wstring(600, L'w'), 0);
	Editor.SetWrap(false);
	const HWND hEditor = Fixture.Hwnd();
	const SIZE Client = Fixture.Client();
	const int nY = Fixture.Point(0).y;
	const POINT Inner{ 100, nY };
	const POINT Right{ Client.cx + 60, nY };
	const POINT Left{ -60, nY };
	const auto reaches = [&](auto _Predicate)
	{
		return(pynote::harness::wait_until([&]()
			{
				pynote::harness::drain_messages();
				return(_Predicate(Editor.HorizontalOffsetDip()));
			}, std::chrono::milliseconds(3000)));
	};

	press_left(hEditor, Inner, WM_LBUTTONDOWN);
	const std::size_t nPressed = Editor.CursorPosition();
	move_held(hEditor, Right);
	// 끌기 이동 자체는 화면을 옮기지 않는다.
	REQUIRE(Editor.HorizontalOffsetDip() == 0.0f);
	const std::size_t nFirst = Editor.CursorPosition();
	REQUIRE(reaches([](float _fScroll) { return(_fScroll >= 100.0f); }));
	REQUIRE(Editor.CursorPosition() > nFirst);
	REQUIRE(Editor.Anchor() == nPressed);
	// 안으로 돌아오면 멈춘다.
	move_held(hEditor, Inner);
	REQUIRE(stays(Editor, Editor.HorizontalOffsetDip()));
	// 멈춘 뒤 놓으면 화면을 두고, 밖에서 놓으면 커서를 보인다.
	move_held(hEditor, Right);
	const float fBefore = Editor.HorizontalOffsetDip();
	REQUIRE(reaches([fBefore](float _fScroll) { return(_fScroll >= fBefore + 200.0f); }));
	press_left(hEditor, Right, WM_LBUTTONUP);
	CHECK(std::abs(Fixture.Point(Editor.CursorPosition()).x - Client.cx / 2) <= 2);
	const float fReleased = Editor.HorizontalOffsetDip();
	REQUIRE(stays(Editor, fReleased));

	// 왼쪽. 선택 안을 누르면 글 끌기가 되므로 먼저 접는다.
	Editor.SetCursorPosition(Editor.CursorPosition());
	REQUIRE(Editor.HorizontalOffsetDip() == fReleased);
	press_left(hEditor, Inner, WM_LBUTTONDOWN);
	move_held(hEditor, Left);
	REQUIRE(reaches([fReleased](float _fScroll) { return(_fScroll <= fReleased - 100.0f); }));
	press_left(hEditor, Left, WM_LBUTTONUP);
}

// 대응 원본 없음. 원본은 페이지를 새로 만든다. 같은 객체를 다시 여는 이식은 새 컨트롤에 글꼴을 줘야 한다.
TEST_CASE("W5 find bar gives its font to the controls of a second initialisation", "[W5-find][WTL-CAP-FI-090]")
{
	C_EDITOR Fixture;
	C_FIND_BAR Bar;
	for (int i = 0; i < 2; ++i)
	{
		INFO("초기화 " << i);
		REQUIRE(Bar.Init(Fixture.Host(), Fixture.Editor, 4001, 4002));
		const HWND hClose = ::GetDlgItem(::GetParent(Bar.FindHwnd()), C_FIND_BAR::CONTROL_CLOSE);
		REQUIRE(hClose != nullptr);
		for (const HWND hControl : { Bar.FindHwnd(), Bar.ReplaceHwnd(), hClose })
		{
			CHECK(::SendMessageW(hControl, WM_GETFONT, 0, 0) != 0);
		}
	}
}

// 대응 원본 없음. 원본 QLineEdit 는 붙여 넣은 줄바꿈을 담는다. 그 글로 찾고 바꾼 결과를 잰 값(probe.py f4).
TEST_CASE("W5 find fields keep pasted line breaks and find and replace with them like the original",
	"[W5-find][WTL-CAP-FI-090][WTL-CAP-FI-092][WTL-CAP-FI-093]")
{
	C_FIND_PAGE Fixture;
	Fixture.Attach(L"1,2,3");
	Fixture.Page().ShowFind(true);
	const HWND hOwner = Fixture.Parent().hwnd();
	const auto paste = [](HWND _hEdit)
	{
		::SetWindowTextW(_hEdit, L"");
		::SendMessageW(_hEdit, WM_PASTE, 0, 0);
		return(window_text(_hEdit));
	};

	set_clipboard_text(hOwner, L"x\r\ny");
	CHECK(paste(Fixture.Find()) == L"x\r\ny");
	::SetWindowTextW(Fixture.Find(), L"");
	::SetFocus(Fixture.Find());
	press(Fixture.Find(), 'V', KEY_CTRL, 0x16);
	CHECK(window_text(Fixture.Find()) == L"x\r\ny");
	::SetWindowTextW(Fixture.Find(), L"");
	press(Fixture.Find(), VK_INSERT, KEY_SHIFT);
	CHECK(window_text(Fixture.Find()) == L"x\r\ny");
	set_clipboard_text(hOwner, L"plain");
	CHECK(paste(Fixture.Find()) == L"plain");

	// 바꿀 글의 줄바꿈은 문단이 된다.
	set_clipboard_text(hOwner, L"\r\n");
	CHECK(paste(Fixture.Replace()) == L"\r\n");
	::SetWindowTextW(Fixture.Find(), L",");
	Fixture.Click(C_FIND_BAR::CONTROL_REPLACE_ALL);
	REQUIRE(Fixture.Editor().PlainText() == L"1\n2\n3");

	// 줄바꿈이 든 찾을 말은 어디에도 없고, 문단을 넘는 선택과도 같지 않다.
	set_clipboard_text(hOwner, L"1\n2");
	CHECK(paste(Fixture.Find()) == L"1\n2");
	::SetWindowTextW(Fixture.Replace(), L"Q");
	::SendMessageW(Fixture.Hwnd(), EM_SETSEL, 0, 3);
	Fixture.Click(C_FIND_BAR::CONTROL_REPLACE);
	CHECK(Fixture.Editor().PlainText() == L"1\n2\n3");
	CHECK(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(0, 0));
	::SendMessageW(Fixture.Hwnd(), EM_SETSEL, 4, 4);
	Fixture.Click(C_FIND_BAR::CONTROL_NEXT);
	CHECK(Fixture.Selection() == std::make_pair<std::size_t, std::size_t>(0, 0));
}

// 대응 원본 없음. 클립보드 기록 같은 다른 쪽이 잠깐 잡고 있어도 줄바꿈이 잘리지 않는다.
TEST_CASE("W5 find fields keep a pasted line break while the clipboard is briefly held", "[W5-find][WTL-CAP-FI-090]")
{
	C_FIND_PAGE Fixture;
	Fixture.Attach(L"1,2,3");
	Fixture.Page().ShowFind(true);
	set_clipboard_text(Fixture.Parent().hwnd(), L"\r\n");
	std::atomic<bool> bHeld{ false };
	std::thread Holder([&bHeld]()
		{
			for (int i = 0; i < 200 && ::OpenClipboard(nullptr) == FALSE; ++i) { ::Sleep(5); }
			bHeld = true;
			::Sleep(25);
			::CloseClipboard();
		});
	while (!bHeld) { ::Sleep(1); }
	::SendMessageW(Fixture.Find(), WM_PASTE, 0, 0);
	Holder.join();
	CHECK(window_text(Fixture.Find()) == L"\r\n");
}

// 대응 원본 없음. 원본 QLineEdit 의 Ctrl+Backspace·Ctrl+Delete 를 잰 표(probes/par2_edfix-a_probe.py f5).
TEST_CASE("W5 find fields delete a word with control backspace and control delete",
	"[W5-find][WTL-CAP-FI-090][WTL-CAP-TI-020]")
{
	struct S_CASE
	{
		const wchar_t* pText;
		DWORD nStart, nEnd;
		UINT nKey;
		unsigned nModifiers;
		const wchar_t* pResult;
		DWORD nResult;
	};
	const S_CASE Cases[] =
	{
		{ L"alpha beta", 10, 10, VK_BACK, KEY_CTRL, L"alpha ", 6 },
		{ L"alpha beta", 0, 0, VK_BACK, KEY_CTRL, L"alpha beta", 0 },
		{ L"alpha beta", 10, 10, VK_DELETE, KEY_CTRL, L"alpha beta", 10 },
		{ L"alpha beta gamma", 0, 0, VK_DELETE, KEY_CTRL, L"beta gamma", 0 },
		{ L"alpha beta gamma", 7, 9, VK_BACK, KEY_CTRL, L"alpha ba gamma", 7 },
		{ L"alpha beta gamma", 7, 9, VK_DELETE, KEY_CTRL, L"alpha ba gamma", 7 },
		{ L"alpha beta gamma", 6, 6, VK_DELETE, KEY_CTRL | KEY_SHIFT, L"alpha beta gamma", 6 },
		{ L"alpha beta", 6, 6, VK_BACK, KEY_CTRL | KEY_SHIFT, L"beta", 0 },
		{ L"a.b,c d", 5, 5, VK_BACK, KEY_CTRL, L"a.b, d", 4 },
		{ L"ab... cd", 5, 5, VK_BACK, KEY_CTRL, L"ab cd", 2 },
		{ L"foo_bar baz", 0, 0, VK_DELETE, KEY_CTRL, L"baz", 0 },
		{ L"  lead", 6, 6, VK_BACK, KEY_CTRL, L"  ", 2 },
		{ L"x   y", 5, 5, VK_BACK, KEY_CTRL, L"x   ", 4 },
		{ L"\uAC00\uB098 \uB2E4\uB77C\uB9C8. xy", 6, 6, VK_BACK, KEY_CTRL, L"\uAC00\uB098 . xy", 3 },
		{ L"a\u00A0b", 3, 3, VK_BACK, KEY_CTRL, L"a\u00A0", 2 },
		{ L"a\u2003b", 0, 0, VK_DELETE, KEY_CTRL, L"b", 0 },
	};
	C_FIND_PAGE Fixture;
	Fixture.Attach(L"alpha");
	Fixture.Page().ShowFind(true);
	for (const HWND hEdit : { Fixture.Find(), Fixture.Replace() })
	{
		::SetFocus(hEdit);
		int nRow = 0;
		for (const S_CASE& Case : Cases)
		{
			INFO("row " << nRow++);
			::SetWindowTextW(hEdit, Case.pText);
			::SendMessageW(hEdit, EM_SETSEL, Case.nStart, Case.nEnd);
			// 실제 키 입력은 Ctrl+Backspace 에 DEL(0x7F) 문자를 함께 낸다.
			press(hEdit, Case.nKey, Case.nModifiers, Case.nKey == VK_BACK ? L'\x7F' : L'\0');
			CHECK(window_text(hEdit) == Case.pResult);
			DWORD nStart = 99;
			DWORD nEnd = 99;
			::SendMessageW(hEdit, EM_GETSEL, reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd));
			CHECK(nStart == Case.nResult);
			CHECK(nEnd == Case.nResult);
		}
	}
}
