#include <catch_amalgamated.hpp>

#include <atlbase.h>

#include "CTextEditor.h"
#include "CDocumentPage.h"
#include "Resource.h"
#include "pynote/harness/win32_harness.h"

#include <commctrl.h>
#include <imm.h>
#include <shlobj_core.h>
// UIA 와 ATL/WTL 헤더는 #undef CreateEvent 앞이다 - 제품 TU 와 같은 순서 계약이다.
#include <uiautomation.h>

// windows.h 의 CreateEvent 매크로가 repositories.h 의 멤버 이름을 바꾸기 전에 걷는다 -
// CDocumentPage.cpp·다른 하네스 TU 와 같은 순서 계약이어야 같은 바이너리 안에서 멤버
// 이름이 갈리지 않는다.
#ifdef CreateEvent
#undef CreateEvent
#endif

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/draft_coordinator.h"
#include "pynote/core/application/save_coordinator.h"
#include "pynote/core/application/window_lifecycle.h"
#include "pynote/core/domain/events.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/storage/migration_runner.h"
#include "pynote/core/storage/repositories.h"

#include <D2DWrapp/D2DBrushCache.h>
#include <D2DWrapp/D2DDevice.h>
#include <D2DWrapp/D2DSwapTarget.h>
#include <D2DWrapp/D2DText.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <functional>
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
#pragma comment(lib, "uiautomationcore")

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::TestWindow;

	// 열거형이 전역이든 컨트롤 안이든 같은 이름으로 쓰도록 InsertText 서명에서 뽑는다.
	template <class C, class R, class A, class B> B second_argument(R (C::*)(A, B));
	using E_SOURCE = decltype(second_argument(&C_TEXT_EDITOR::InsertText));

	constexpr unsigned KEY_SHIFT = 1;
	constexpr unsigned KEY_CTRL = 2;
	constexpr unsigned KEY_ALT = 4;
	constexpr unsigned KEY_WIN = 8;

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
			Set(VK_LWIN, (_nMask & KEY_WIN) != 0);
			for (const int nKey : { VK_RSHIFT, VK_RCONTROL, VK_RMENU, VK_RWIN }) { Set(nKey, false); }
			REQUIRE(::SetKeyboardState(Keys) != FALSE);
		}
		~C_MODIFIERS() { ::SetKeyboardState(m_Previous); }
		C_MODIFIERS(const C_MODIFIERS&) = delete;
		C_MODIFIERS& operator=(const C_MODIFIERS&) = delete;

	private:
		BYTE m_Previous[256]{};
	};

	std::string esc(std::wstring_view _sText)
	{
		std::string Result;
		for (const wchar_t ch : _sText)
		{
			if (ch >= 0x20 && ch < 0x7F && ch != L'\\') { Result.push_back(static_cast<char>(ch)); continue; }
			char Buffer[8]{};
			std::snprintf(Buffer, sizeof(Buffer), "\\u%04X", static_cast<unsigned>(ch));
			Result += Buffer;
		}
		return(Result);
	}

	std::string to_utf8(std::wstring_view _sValue)
	{
		if (_sValue.empty()) { return(std::string{}); }
		const int nRequired = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
			_sValue.data(), static_cast<int>(_sValue.size()), nullptr, 0, nullptr, nullptr);
		REQUIRE(nRequired > 0);
		std::string Result(static_cast<std::size_t>(nRequired), '\0');
		REQUIRE(::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, _sValue.data(),
			static_cast<int>(_sValue.size()), Result.data(), nRequired, nullptr, nullptr) == nRequired);
		return(Result);
	}

	// ---- 메시지 ----
	// Alt 만 눌린 키는 Windows 처럼 WM_SYS* 로 보낸다(Ctrl+Alt 는 AltGr 라 WM_KEYDOWN 이다).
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

	void send_char(HWND _hWnd, wchar_t _ch, unsigned _nModifiers = 0)
	{
		const C_MODIFIERS Held(_nModifiers);
		::SendMessageW(_hWnd, WM_CHAR, _ch, 1);
	}

	void type_text(HWND _hWnd, std::wstring_view _sText)
	{
		for (const wchar_t ch : _sText)
		{
			UINT nKey = VK_PACKET;
			if (ch == L'\r') { nKey = VK_RETURN; }
			else if (ch == L'\t') { nKey = VK_TAB; }
			else if (ch < 0x80)
			{
				const SHORT nScan = ::VkKeyScanW(ch);
				if (nScan != -1) { nKey = LOBYTE(nScan); }
			}
			press(_hWnd, nKey, 0, ch);
		}
	}

	void undo_key(HWND _hWnd) { press(_hWnd, 'Z', KEY_CTRL, 0x1A); }
	void redo_key(HWND _hWnd) { press(_hWnd, 'Y', KEY_CTRL, 0x19); }

	LPARAM pack_point(POINT _Point)
	{
		return(MAKELPARAM(static_cast<WORD>(static_cast<short>(_Point.x)),
			static_cast<WORD>(static_cast<short>(_Point.y))));
	}

	void mouse_down(HWND _hWnd, POINT _Point, WPARAM _nKeys = 0)
	{
		::SendMessageW(_hWnd, WM_LBUTTONDOWN, MK_LBUTTON | _nKeys, pack_point(_Point));
	}

	void mouse_move(HWND _hWnd, POINT _Point)
	{
		::SendMessageW(_hWnd, WM_MOUSEMOVE, MK_LBUTTON, pack_point(_Point));
	}

	void mouse_up(HWND _hWnd, POINT _Point, WPARAM _nKeys = 0)
	{
		::SendMessageW(_hWnd, WM_LBUTTONUP, _nKeys, pack_point(_Point));
	}

	void click(HWND _hWnd, POINT _Point)
	{
		mouse_down(_hWnd, _Point);
		mouse_up(_hWnd, _Point);
	}

	void double_click(HWND _hWnd, POINT _Point)
	{
		click(_hWnd, _Point);
		::SendMessageW(_hWnd, WM_LBUTTONDBLCLK, MK_LBUTTON, pack_point(_Point));
		mouse_up(_hWnd, _Point);
	}

	LRESULT can_undo(HWND _hWnd) { return(::SendMessageW(_hWnd, EM_CANUNDO, 0, 0)); }

	std::wstring window_text(HWND _hWnd)
	{
		std::wstring Text(static_cast<std::size_t>(::GetWindowTextLengthW(_hWnd)) + 1, L'\0');
		Text.resize(static_cast<std::size_t>(::GetWindowTextW(_hWnd, Text.data(), static_cast<int>(Text.size()))));
		return(Text);
	}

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

		// lParam 에 실린 비트의 값만 채운다 - 컨트롤이 lParam 을 잘못 넘기면 값이 비어 드러난다.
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

		void SetResult(std::wstring _sResult) { m_pScript->sResult = std::move(_sResult); }

		void Start(HWND _hWnd) const { ::SendMessageW(_hWnd, WM_IME_STARTCOMPOSITION, 0, 0); }
		void End(HWND _hWnd) const { ::SendMessageW(_hWnd, WM_IME_ENDCOMPOSITION, 0, 0); }
		void Cancel(HWND _hWnd) const { ::SendMessageW(_hWnd, WM_IME_COMPOSITION, 0, 0); }

		void Preedit(HWND _hWnd, std::wstring _sComposition)
		{
			m_pScript->nCursor = static_cast<int>(_sComposition.size());
			m_pScript->sComposition = std::move(_sComposition);
			::SendMessageW(_hWnd, WM_IME_COMPOSITION, 0, GCS_COMPSTR | GCS_CURSORPOS);
		}

		void Commit(HWND _hWnd, std::wstring _sResult)
		{
			m_pScript->sResult = std::move(_sResult);
			::SendMessageW(_hWnd, WM_IME_COMPOSITION, 0, GCS_RESULTSTR);
		}

		void CommitAndPreedit(HWND _hWnd, std::wstring _sResult, std::wstring _sComposition)
		{
			m_pScript->sResult = std::move(_sResult);
			m_pScript->nCursor = static_cast<int>(_sComposition.size());
			m_pScript->sComposition = std::move(_sComposition);
			::SendMessageW(_hWnd, WM_IME_COMPOSITION, 0, GCS_RESULTSTR | GCS_COMPSTR | GCS_CURSORPOS);
		}

	private:
		std::shared_ptr<S_IME_SCRIPT> m_pScript;
	};

	// 트리거 메시지가 온 순간 대상 편집기에 확정 결과를 보낸다 - IME 가 포커스 이동이나
	// 파괴 도중에 결과를 밀어 넣는 상황의 재현이다.
	struct S_INJECT
	{
		HWND hTarget{};
		UINT uTrigger{ 0 };
		bool bFired{ false };
		bool bTargetAlive{ false };
	};

	LRESULT CALLBACK inject_result_subclass(HWND _hWnd, UINT _uMessage, WPARAM _wParam,
		LPARAM _lParam, UINT_PTR _nId, DWORD_PTR _nReference)
	{
		auto* pInject = reinterpret_cast<S_INJECT*>(_nReference);
		if (_uMessage == pInject->uTrigger && !pInject->bFired)
		{
			pInject->bFired = true;
			pInject->bTargetAlive = ::IsWindow(pInject->hTarget) != FALSE;
			::SendMessageW(pInject->hTarget, WM_IME_COMPOSITION, 0, GCS_RESULTSTR);
			::SendMessageW(pInject->hTarget, WM_IME_ENDCOMPOSITION, 0, 0);
		}
		if (_uMessage == WM_NCDESTROY) { ::RemoveWindowSubclass(_hWnd, &inject_result_subclass, _nId); }
		return(::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam));
	}

	// ---- 클립보드 ----
	void open_clipboard(HWND _hOwner)
	{
		REQUIRE(pynote::harness::wait_until(
			[_hOwner]() { return(::OpenClipboard(_hOwner) != FALSE); }, std::chrono::milliseconds(2000)));
	}

	void set_clipboard_text(HWND _hOwner, const std::wstring& _sText)
	{
		open_clipboard(_hOwner);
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

	void set_clipboard_files(HWND _hOwner, const std::wstring& _sPath)
	{
		open_clipboard(_hOwner);
		REQUIRE(::EmptyClipboard());
		// 목록은 이중 NUL 로 끝난다 - ZEROINIT 이 두 NUL 을 만든다.
		const SIZE_T nBytes = sizeof(DROPFILES) + (_sPath.size() + 2) * sizeof(wchar_t);
		HGLOBAL hDrop = ::GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, nBytes);
		REQUIRE(hDrop != nullptr);
		auto* pDrop = static_cast<DROPFILES*>(::GlobalLock(hDrop));
		REQUIRE(pDrop != nullptr);
		pDrop->pFiles = sizeof(DROPFILES);
		pDrop->fWide = TRUE;
		std::memcpy(reinterpret_cast<BYTE*>(pDrop) + sizeof(DROPFILES), _sPath.c_str(),
			_sPath.size() * sizeof(wchar_t));
		::GlobalUnlock(hDrop);
		REQUIRE(::SetClipboardData(CF_HDROP, hDrop) == hDrop);
		REQUIRE(::CloseClipboard());
	}

	std::optional<std::wstring> clipboard_text(HWND _hOwner)
	{
		open_clipboard(_hOwner);
		std::optional<std::wstring> Result;
		if (HANDLE hData = ::GetClipboardData(CF_UNICODETEXT))
		{
			if (const auto* pText = static_cast<const wchar_t*>(::GlobalLock(hData)))
			{
				Result = pText;
				::GlobalUnlock(hData);
			}
		}
		REQUIRE(::CloseClipboard());
		return(Result);
	}

	// 지금 클립보드에 실린 형식 중 평문 계열(과 Windows 가 합성하는 것)이 아닌 것의 수다.
	int non_plain_clipboard_formats(HWND _hOwner)
	{
		open_clipboard(_hOwner);
		int nOther = 0;
		for (UINT nFormat = ::EnumClipboardFormats(0); nFormat != 0; nFormat = ::EnumClipboardFormats(nFormat))
		{
			if (nFormat != CF_UNICODETEXT && nFormat != CF_TEXT && nFormat != CF_OEMTEXT && nFormat != CF_LOCALE)
			{
				++nOther;
			}
		}
		REQUIRE(::CloseClipboard());
		return(nOther);
	}

	// ---- 프레임 ----
	struct S_PIXELS
	{
		std::vector<BYTE> Bytes;
		UINT nWidth{ 0 };
		UINT nHeight{ 0 };
		UINT nPitch{ 0 };
		bool bOk{ false };

		// BGRA 순서다.
		COLORREF At(UINT _nX, UINT _nY) const
		{
			const std::size_t nOffset =
				static_cast<std::size_t>(_nY) * nPitch + static_cast<std::size_t>(_nX) * 4;
			return(RGB(Bytes[nOffset + 2], Bytes[nOffset + 1], Bytes[nOffset]));
		}

		std::size_t CountNotBackground() const
		{
			const COLORREF Background = this->At(1, 1);
			std::size_t nCount = 0;
			for (UINT nY = 0; nY < nHeight; ++nY)
			{
				for (UINT nX = 0; nX < nWidth; ++nX)
				{
					if (this->At(nX, nY) != Background) { ++nCount; }
				}
			}
			return(nCount);
		}

		std::size_t CountNear(COLORREF _Colour) const
		{
			std::size_t nCount = 0;
			for (UINT nY = 0; nY < nHeight; ++nY)
			{
				for (UINT nX = 0; nX < nWidth; ++nX)
				{
					const COLORREF Pixel = this->At(nX, nY);
					if (std::abs(GetRValue(Pixel) - GetRValue(_Colour)) <= 2 &&
						std::abs(GetGValue(Pixel) - GetGValue(_Colour)) <= 2 &&
						std::abs(GetBValue(Pixel) - GetBValue(_Colour)) <= 2) { ++nCount; }
				}
			}
			return(nCount);
		}
	};

	// CopyFromBitmap 앞의 Flush 는 필수다(w4_card_dnd_test.cpp 실측).
	void capture_frame(ID2D1DeviceContext* _pDc, S_PIXELS* _pOut)
	{
		_pOut->bOk = false;
		CComPtr<ID2D1Image> pImage;
		_pDc->GetTarget(&pImage);
		if (!pImage) { return; }
		CComPtr<ID2D1Bitmap1> pTarget;
		if (FAILED(pImage->QueryInterface(__uuidof(ID2D1Bitmap1),
			reinterpret_cast<void**>(&pTarget))) || !pTarget) { return; }
		const D2D1_SIZE_U Size = pTarget->GetPixelSize();
		if (Size.width == 0 || Size.height == 0) { return; }
		const D2D1_BITMAP_PROPERTIES1 Properties = D2D1::BitmapProperties1(
			D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
		CComPtr<ID2D1Bitmap1> pCopy;
		if (FAILED(_pDc->CreateBitmap(Size, nullptr, 0, Properties, &pCopy)) || !pCopy) { return; }
		_pDc->Flush();
		if (FAILED(pCopy->CopyFromBitmap(nullptr, pTarget, nullptr))) { return; }
		_pDc->Flush();
		D2D1_MAPPED_RECT Mapped{};
		if (FAILED(pCopy->Map(D2D1_MAP_OPTIONS_READ, &Mapped))) { return; }
		_pOut->nWidth = Size.width;
		_pOut->nHeight = Size.height;
		_pOut->nPitch = Mapped.pitch;
		_pOut->Bytes.assign(Mapped.bits,
			Mapped.bits + static_cast<std::size_t>(Mapped.pitch) * Size.height);
		pCopy->Unmap();
		_pOut->bOk = true;
	}

	// ---- 컨트롤 단독 픽스처 ----
	struct S_SEEN
	{
		E_SOURCE eSource;
		std::size_t nAdded;
		std::wstring sText;
		bool bComposing;
	};

	class C_SURFACE
	{
	public:
		explicit C_SURFACE(bool _bServices = false, int _nWidth = 500, int _nHeight = 300)
			: m_Host(pynote::harness::TestWindowOptions{ L"W5 editor", 900, 700, true })
		{
			if (_bServices)
			{
				REQUIRE(m_Device.Initialize());
				REQUIRE(m_Text.Initialize(&m_Device));
				REQUIRE(m_Brushes.Initialize(&m_Device));
				Editor.AttachRenderServices(&m_Device, &m_Brushes, &m_Text);
			}
			RECT Frame{ 0, 0, _nWidth, _nHeight };
			REQUIRE(Editor.Create(m_Host.hwnd(), Frame, nullptr,
				WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL, WS_EX_CLIENTEDGE,
				static_cast<UINT>(IDC_DOCUMENT_EDITOR)) != nullptr);
			Editor.SetImeReader(Ime.Reader());
			Editor.SetContentChangedHandler([this](const auto& _Change)
				{
					Seen.push_back(S_SEEN{ _Change.eSource, _Change.nAddedChars,
						Editor.PlainText(), Editor.IsComposing() });
				});
			::SetFocus(Editor.m_hWnd);
			pynote::harness::drain_messages();
		}

		~C_SURFACE()
		{
			Editor.SetContentChangedHandler({});
			if (Editor.IsWindow()) { Editor.DestroyWindow(); }
		}

		C_SURFACE(const C_SURFACE&) = delete;
		C_SURFACE& operator=(const C_SURFACE&) = delete;

		HWND Hwnd() const { return(Editor.m_hWnd); }
		HWND Host() const { return(m_Host.hwnd()); }
		std::string Text() const { return(esc(Editor.PlainText())); }
		d2d::C_D2D_DEVICE& Device() { return(m_Device); }
		d2d::C_D2D_BRUSH_CACHE& Brushes() { return(m_Brushes); }

		std::pair<std::size_t, std::size_t> Selection() const
		{
			return { Editor.Anchor(), Editor.CursorPosition() };
		}

		// 마지막 호출 뒤 통지가 정확히 한 번이었는지 확인하고 그 통지를 돌려준다.
		S_SEEN TakeOne()
		{
			REQUIRE(Seen.size() == 1);
			const S_SEEN Result = Seen.front();
			Seen.clear();
			return(Result);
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

	private:
		// 선언 순서 = 편집기가 장치 서비스보다 먼저 파괴된다.
		d2d::C_D2D_DEVICE m_Device;
		d2d::C_D2D_TEXT m_Text;
		d2d::C_D2D_BRUSH_CACHE m_Brushes;
		TestWindow m_Host;

	public:
		C_TEXT_EDITOR Editor;
		C_IME Ime;
		std::vector<S_SEEN> Seen;
	};

	// ---- 진짜 DB 위의 페이지 픽스처 ----
	class C_SURFACE_PAGE
	{
	public:
		inline static const std::string DocumentA = "document-w5-a";
		inline static const std::string DocumentB = "document-w5-b";
		inline static const std::string WorkspaceId = "window-w5";

		C_SURFACE_PAGE()
			: m_Path(std::filesystem::temp_directory_path() /
				("NoteEx-W5-surface-" + std::to_string(::GetCurrentProcessId()) + "-" +
				std::to_string(++s_nSequence) + ".db")), m_Repositories(m_Database),
			  m_DraftStore(m_Database, m_Repositories),
			  m_Parent(pynote::harness::TestWindowOptions{ L"W5 surface page", 960, 480, true })
		{
			this->remove_();
			REQUIRE(m_Database.Open(m_Path.string()));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, m_Path.string());
			REQUIRE(Runner.Run(m_Database) == storage::E_MIGRATE_RESULT::Ok);
			for (const std::string& sId : { DocumentA, DocumentB })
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
				WorkspaceId, { DocumentA, DocumentB }, DocumentA, &Workspace) == storage::E_REPO_RESULT::Ok);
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
			this->Open(DocumentA);
		}

		~C_SURFACE_PAGE()
		{
			m_Page.reset();
			m_Save.reset();
			m_Drafts.reset();
			m_CardService.reset();
			m_Database.Close();
			this->remove_();
		}

		C_SURFACE_PAGE(const C_SURFACE_PAGE&) = delete;
		C_SURFACE_PAGE& operator=(const C_SURFACE_PAGE&) = delete;

		// 같은 페이지 객체로 다시 여는 것이 CMain 의 재채움 경로다(Cleanup 뒤 Init).
		void Open(const std::string& _sDocumentId)
		{
			REQUIRE(m_Page->Init(::GetModuleHandleW(nullptr), m_hLeft, m_hRight,
				m_Database, m_Repositories, *m_CardService, *m_Drafts, *m_Save,
				WorkspaceId, _sDocumentId,
				[](HWND) { return(C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Save); }));
			m_Page->Editor().SetImeReader(Ime.Reader());
		}

		C_DOCUMENT_PAGE& Page() { return(*m_Page); }
		C_TEXT_EDITOR& Editor() { return(m_Page->Editor()); }
		HWND Hwnd() const { return(m_Page->EditorHwnd()); }
		HWND EditorHost() const { return(m_hRight); }
		HWND Owner() const { return(m_Parent.hwnd()); }
		std::string Text() { return(esc(this->Editor().PlainText())); }
		storage::C_DATABASE& Database() { return(m_Database); }
		storage::C_REPOSITORIES& Repositories() { return(m_Repositories); }

		void Paste(const std::wstring& _sText)
		{
			set_clipboard_text(m_Parent.hwnd(), _sText);
			::SendMessageW(this->Hwnd(), WM_PASTE, 0, 0);
		}

		bool CtrlEnter()
		{
			const C_MODIFIERS Held(KEY_CTRL);
			MSG Message{ this->Hwnd(), WM_KEYDOWN, VK_RETURN, 1, 0, { 0, 0 } };
			return(m_Page->PreTranslateMessage(&Message));
		}

		std::vector<domain::S_CARD> Cards(const std::string& _sDocumentId = DocumentA)
		{
			std::vector<domain::S_CARD> Result;
			REQUIRE(m_Repositories.ListCards(_sDocumentId, &Result) == storage::E_REPO_RESULT::Ok);
			return(Result);
		}

		domain::S_CARD Card(const std::string& _sDocumentId = DocumentA)
		{
			const auto Values = this->Cards(_sDocumentId);
			REQUIRE(Values.size() == 1);
			return(Values.front());
		}

		// 살아 있는 편집 세션(초안 코디네이터가 들고 있는 것)이다. DB 보호 시점을 기다리지 않는다.
		// 원본 page.editor.session 은 카드 세션이다 - 빈 편집면의 NEW 초안 세션(new_session)은 뺀다.
		std::optional<app::S_DRAFT_SESSION> Session() const
		{
			for (auto it = m_DraftIds.rbegin(); it != m_DraftIds.rend(); ++it)
			{
				if (const auto Value = m_Drafts->Session(*it); Value && Value->sCardId) { return(Value); }
			}
			return(std::nullopt);
		}

		C_IME Ime;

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

	void require_creation_sources(C_SURFACE_PAGE& _Fixture, const domain::S_CARD& _Card,
		domain::E_CARD_SOURCE _eCard, domain::E_CAPTURE_OPERATION_SOURCE _eOperation,
		domain::E_EVENT_SOURCE _eEvent)
	{
		REQUIRE(_Card.eSource == _eCard);
		domain::S_CAPTURE_OPERATION Operation;
		REQUIRE(_Fixture.Repositories().GetCaptureOperation(_Card.sOperationId, &Operation) ==
			storage::E_REPO_RESULT::Ok);
		REQUIRE(Operation.eSource == _eOperation);
		std::vector<domain::S_EDIT_EVENT> Events;
		REQUIRE(_Fixture.Repositories().ListEvents(_Card.sDocumentId, &Events) == storage::E_REPO_RESULT::Ok);
		std::size_t nCreate = 0;
		for (const auto& Event : Events)
		{
			if (Event.sCardId != _Card.sId || Event.eEventType != domain::E_EVENT_TYPE::Create) { continue; }
			++nCreate;
			REQUIRE(Event.eSource == _eEvent);
		}
		REQUIRE(nCreate == 1);
	}

	// ---- UIA: 클라이언트는 다른 스레드(MTA), 편집기는 STA UI 스레드 ----
	struct S_UIA_CLIENT
	{
		std::atomic<bool> bDone{ false };
		HRESULT hElement{ E_FAIL };
		HRESULT hPattern{ E_FAIL };
		HRESULT hGet{ E_FAIL };
		HRESULT hSet{ E_FAIL };
		CONTROLTYPEID nControlType{ 0 };
		std::wstring sName;
		BOOL bFocusable{ FALSE };
		BOOL bHasFocus{ FALSE };
		BOOL bEnabled{ FALSE };
		BOOL bReadOnly{ TRUE };
		UIA_HWND hNative{};
		std::wstring sValue;
		std::wstring sValueAfter;
	};

	std::wstring bstr_text(const CComBSTR& _sValue)
	{
		return(_sValue.m_str == nullptr ? std::wstring{} : std::wstring(_sValue.m_str, _sValue.Length()));
	}

	void run_uia_client(HWND _hEditor, const std::shared_ptr<S_UIA_CLIENT>& _pState)
	{
		const HRESULT hInit = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		{
			CComPtr<IUIAutomation> pAutomation;
			CComPtr<IUIAutomationElement> pElement;
			if (SUCCEEDED(pAutomation.CoCreateInstance(__uuidof(CUIAutomation))))
			{
				_pState->hElement = pAutomation->ElementFromHandle(_hEditor, &pElement);
			}
			if (pElement)
			{
				pElement->get_CurrentControlType(&_pState->nControlType);
				CComBSTR sName;
				pElement->get_CurrentName(&sName);
				_pState->sName = bstr_text(sName);
				pElement->get_CurrentIsKeyboardFocusable(&_pState->bFocusable);
				pElement->get_CurrentHasKeyboardFocus(&_pState->bHasFocus);
				pElement->get_CurrentIsEnabled(&_pState->bEnabled);
				pElement->get_CurrentNativeWindowHandle(&_pState->hNative);
				CComPtr<IUIAutomationValuePattern> pValue;
				_pState->hPattern = pElement->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&pValue));
				if (pValue)
				{
					CComBSTR sValue;
					_pState->hGet = pValue->get_CurrentValue(&sValue);
					_pState->sValue = bstr_text(sValue);
					pValue->get_CurrentIsReadOnly(&_pState->bReadOnly);
					CComBSTR sNew(L"x\r\ny");
					_pState->hSet = pValue->SetValue(sNew);
					CComBSTR sAfter;
					pValue->get_CurrentValue(&sAfter);
					_pState->sValueAfter = bstr_text(sAfter);
				}
			}
		}
		if (SUCCEEDED(hInit)) { ::CoUninitialize(); }
		_pState->bDone = true;
	}
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_first_input_state_rows[preedit-start]
TEST_CASE("PLAN-W5-0023 preedit start creates no card", "[W5-surface][WTL-CAP-TI-005]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	Fixture.Ime.Start(hEditor);
	Fixture.Ime.Preedit(hEditor, L"ㅎ");
	REQUIRE(Fixture.Cards().empty());
	REQUIRE_FALSE(Fixture.Session());
	REQUIRE(Fixture.Editor().IsComposing());
	REQUIRE(esc(Fixture.Editor().Preedit()) == esc(L"ㅎ"));
	REQUIRE(Fixture.Text() == "");
	REQUIRE(window_text(hEditor).empty());
	REQUIRE(can_undo(hEditor) == 0);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_first_input_state_rows[ime-commit]
TEST_CASE("PLAN-W5-0024 ime commit creates one typing card", "[W5-surface][WTL-CAP-TI-005]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	Fixture.Ime.Start(hEditor);
	Fixture.Ime.Preedit(hEditor, L"ㅎ");
	Fixture.Ime.Preedit(hEditor, L"하");
	Fixture.Ime.Commit(hEditor, L"한");
	Fixture.Ime.End(hEditor);
	const auto Card = Fixture.Card();
	REQUIRE(Card.sBody == to_utf8(L"한"));
	require_creation_sources(Fixture, Card, domain::E_CARD_SOURCE::Typing,
		domain::E_CAPTURE_OPERATION_SOURCE::Typing, domain::E_EVENT_SOURCE::Typing);
	REQUIRE(Fixture.Text() == esc(L"한"));
	REQUIRE(Fixture.Session());
	REQUIRE_FALSE(Fixture.Editor().IsComposing());
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_first_input_state_rows[ime-empty-commit]
TEST_CASE("PLAN-W5-0025 empty ime commit creates nothing", "[W5-surface]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	Fixture.Ime.Start(hEditor);
	Fixture.Ime.Commit(hEditor, L"");
	Fixture.Ime.End(hEditor);
	REQUIRE(Fixture.Cards().empty());
	REQUIRE_FALSE(Fixture.Session());
	REQUIRE(Fixture.Text() == "");
	REQUIRE(can_undo(hEditor) == 0);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_first_input_state_rows[ime-cancel]
TEST_CASE("PLAN-W5-0026 ime cancel creates nothing", "[W5-surface]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	// lParam 0 취소.
	Fixture.Ime.Start(hEditor);
	Fixture.Ime.Preedit(hEditor, L"ㅎ");
	Fixture.Ime.Cancel(hEditor);
	REQUIRE_FALSE(Fixture.Editor().IsComposing());
	Fixture.Ime.End(hEditor);
	// 빈 조합 문자열(마지막 자모를 지운 경우).
	Fixture.Ime.Start(hEditor);
	Fixture.Ime.Preedit(hEditor, L"ㅎ");
	Fixture.Ime.Preedit(hEditor, L"");
	REQUIRE_FALSE(Fixture.Editor().IsComposing());
	Fixture.Ime.End(hEditor);
	REQUIRE(Fixture.Cards().empty());
	REQUIRE_FALSE(Fixture.Session());
	REQUIRE(Fixture.Text() == "");
	REQUIRE(can_undo(hEditor) == 0);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_preedit_paste_commit_stays_on_one_card
TEST_CASE("PLAN-W5-0028 preedit paste commit stays on one card", "[W5-surface]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	Fixture.Ime.Start(hEditor);
	Fixture.Ime.Preedit(hEditor, L"ㅎ");
	Fixture.Paste(L"붙여넣기");
	const auto Pasted = Fixture.Card();
	require_creation_sources(Fixture, Pasted, domain::E_CARD_SOURCE::Paste,
		domain::E_CAPTURE_OPERATION_SOURCE::Paste, domain::E_EVENT_SOURCE::Paste);
	Fixture.Ime.Commit(hEditor, L"한");
	Fixture.Ime.End(hEditor);
	REQUIRE(Fixture.Card().sId == Pasted.sId);
	REQUIRE(Fixture.Text() == esc(L"붙여넣기한"));
	const auto Session = Fixture.Session();
	REQUIRE(Session);
	REQUIRE(Session->sCardId == Pasted.sId);
	REQUIRE(Session->sText == to_utf8(L"붙여넣기한"));
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_first_input_undo_is_preserved[first-character]
TEST_CASE("PLAN-W5-0029 first character undo is preserved", "[W5-surface][WTL-CAP-TI-006]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	type_text(hEditor, L"x");
	REQUIRE(Fixture.Cards().size() == 1);
	undo_key(hEditor);
	REQUIRE(Fixture.Text() == "");
	REQUIRE(Fixture.Cards().size() == 1);
	const auto Session = Fixture.Session();
	REQUIRE(Session);
	REQUIRE(Session->sText == "");
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_first_input_undo_is_preserved[first-paste]
TEST_CASE("PLAN-W5-0030 first paste undo is preserved", "[W5-surface][WTL-CAP-TI-006]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	Fixture.Paste(L"첫 붙여넣기");
	REQUIRE(Fixture.Cards().size() == 1);
	undo_key(hEditor);
	REQUIRE(Fixture.Text() == "");
	REQUIRE(Fixture.Cards().size() == 1);
	const auto Session = Fixture.Session();
	REQUIRE(Session);
	REQUIRE(Session->sText == "");
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_attach_keeps_clean_baseline_cursor_and_undo
TEST_CASE("PLAN-W5-0031 attach keeps clean baseline cursor and undo", "[W5-surface][WTL-CAP-TI-006][WTL-CAP-TI-003][WTL-CAP-NC-001]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	const std::wstring sText = L"첫 문단\n\U0001F600 끝";
	Fixture.Paste(sText);
	const auto Card = Fixture.Card();
	REQUIRE(Card.sBody == to_utf8(sText));
	const auto Session = Fixture.Session();
	REQUIRE(Session);
	REQUIRE(Session->sCardId == Card.sId);
	REQUIRE(Session->sBaseRevisionId == Card.sCurrentRevisionId);
	REQUIRE_FALSE(Session->bDirty);
	REQUIRE(Session->nCursorPositionQchar == static_cast<std::int64_t>(sText.size()));
	REQUIRE(Fixture.Editor().CursorPosition() == sText.size());
	REQUIRE(Fixture.Editor().Anchor() == sText.size());
	undo_key(hEditor);
	REQUIRE(Fixture.Text() == "");
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_first_input_creation_keeps_existing_editor_focus
TEST_CASE("PLAN-W5-0037 first input creation keeps existing editor focus", "[W5-surface][WTL-CAP-NC-001][WTL-CAP-TI-006]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	C_TEXT_EDITOR* const pEditor = &Fixture.Editor();
	REQUIRE(pEditor->m_hWnd == hEditor);
	::SetFocus(hEditor);
	type_text(hEditor, L"a");
	REQUIRE(Fixture.Cards().size() == 1);
	REQUIRE(::GetFocus() == hEditor);
	REQUIRE(Fixture.Hwnd() == hEditor);
	REQUIRE(&Fixture.Editor() == pEditor);
	REQUIRE(can_undo(hEditor) != 0);
	int nSurfaces = 0;
	::EnumChildWindows(Fixture.EditorHost(), [](HWND _hChild, LPARAM _lParam) -> BOOL
		{
			wchar_t Class[64]{};
			::GetClassNameW(_hChild, Class, 64);
			if (std::wcscmp(Class, L"NoteExEditor") == 0) { ++*reinterpret_cast<int*>(_lParam); }
			return(TRUE);
		}, reinterpret_cast<LPARAM>(&nSurfaces));
	REQUIRE(nSurfaces == 1);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_ctrl_enter_is_plain_line_break
TEST_CASE("PLAN-W5-0056 ctrl enter is plain line break", "[W5-surface][WTL-CAP-FI-095]")
{
	{
		C_SURFACE_PAGE Fixture;
		type_text(Fixture.Hwnd(), L"a");
		REQUIRE(Fixture.CtrlEnter());
		REQUIRE(Fixture.Text() == esc(L"a\n"));
		REQUIRE(Fixture.Cards().size() == 1);
		const auto Session = Fixture.Session();
		REQUIRE(Session);
		REQUIRE(Session->sText == "a\n");
	}
	{
		C_SURFACE_PAGE Fixture;
		REQUIRE(Fixture.CtrlEnter());
		REQUIRE(Fixture.Text() == esc(L"\n"));
		REQUIRE(Fixture.Cards().empty());
	}
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_url_only_mime_paste_does_not_insert_text
TEST_CASE("PLAN-W5-0059 url only paste does not insert text", "[W5-surface][WTL-CAP-TI-012]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	set_clipboard_files(Fixture.Owner(), L"C:\\w5\\note.md");
	REQUIRE_FALSE(::IsClipboardFormatAvailable(CF_UNICODETEXT));
	::SendMessageW(hEditor, WM_PASTE, 0, 0);
	press(hEditor, 'V', KEY_CTRL, 0x16);
	REQUIRE(Fixture.Text() == "");
	REQUIRE(Fixture.Cards().empty());
	REQUIRE(can_undo(hEditor) == 0);
	std::vector<domain::S_EDIT_EVENT> Events;
	REQUIRE(Fixture.Repositories().ListEvents(C_SURFACE_PAGE::DocumentA, &Events) ==
		storage::E_REPO_RESULT::Ok);
	REQUIRE(Events.empty());
	// 선택이 있어도 지우지 않는다.
	type_text(hEditor, L"ab");
	::SendMessageW(hEditor, EM_SETSEL, 0, 2);
	set_clipboard_files(Fixture.Owner(), L"C:\\w5\\note.md");
	::SendMessageW(hEditor, WM_PASTE, 0, 0);
	REQUIRE(Fixture.Text() == "ab");
	REQUIRE(Fixture.Editor().Anchor() == 0);
	REQUIRE(Fixture.Editor().CursorPosition() == 2);
}

// 대응 원본: tests/ui/test_stabilization_performance.py::test_1mb_and_10mb_plain_text_edit_load_latency
TEST_CASE("PLAN-W5-0063 one and ten mebibyte text load latency", "[W5-surface]")
{
	C_SURFACE Surface(true, 800, 600);
	const std::wstring sLine = std::wstring(79, L'a') + L"\n";
	for (const std::size_t nMebibytes : { std::size_t{ 1 }, std::size_t{ 10 } })
	{
		const std::size_t nLines = nMebibytes * 1024 * 1024 / 80;
		std::wstring sText;
		sText.reserve(nLines * sLine.size());
		for (std::size_t nIndex = 0; nIndex < nLines; ++nIndex) { sText += sLine; }
		const auto Started = std::chrono::steady_clock::now();
		Surface.Editor.LoadText(sText, 0);
		REQUIRE(Surface.Editor.Render());
		pynote::harness::drain_messages();
		const auto Elapsed = std::chrono::steady_clock::now() - Started;
		const double dMs = std::chrono::duration<double, std::milli>(Elapsed).count();
		WARN(nMebibytes << " MiB load elapsed_ms=" << dMs);
		CAPTURE(nMebibytes, dMs);
		REQUIRE(Elapsed < std::chrono::seconds(10));
		const bool bSame = Surface.Editor.PlainText() == sText;
		REQUIRE(bSame);
	}
	// 한 줄 1 MiB 는 배치 시간을 기록만 한다(계약: 로그).
	const std::wstring sLong(1024 * 1024, L'a');
	const auto Started = std::chrono::steady_clock::now();
	Surface.Editor.LoadText(sLong, 0);
	REQUIRE(Surface.Editor.Render());
	const double dMs = std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now() - Started).count();
	WARN("one line 1 MiB first layout elapsed_ms=" << dMs);
	const bool bSame = Surface.Editor.PlainText() == sLong;
	REQUIRE(bSame);
}

// 대응 원본 없음. 지시서 J1/J2(재채움 페이지, 파괴 중 IME 확정).
TEST_CASE("W5 refilled page starts empty and detaches the handler before teardown", "[W5-surface][WTL-CAP-FI-080][WTL-CAP-TI-007]")
{
	{
		C_SURFACE_PAGE Fixture;
		type_text(Fixture.Hwnd(), L"ab");
		REQUIRE(Fixture.Cards().size() == 1);
		// 짝을 기다리는 상위 서로게이트도 새 창으로 넘어가면 안 된다.
		send_char(Fixture.Hwnd(), 0xD83D);
		REQUIRE(Fixture.Page().Cleanup());
		Fixture.Open(C_SURFACE_PAGE::DocumentB);
		const HWND hEditor = Fixture.Hwnd();
		REQUIRE(Fixture.Text() == "");
		REQUIRE(can_undo(hEditor) == 0);
		REQUIRE_FALSE(Fixture.Editor().IsComposing());
		send_char(hEditor, 0xDE00);
		REQUIRE(Fixture.Text() == "");
		REQUIRE(Fixture.Cards(C_SURFACE_PAGE::DocumentB).empty());
		type_text(hEditor, L"a");
		REQUIRE(Fixture.Card(C_SURFACE_PAGE::DocumentB).sBody == "a");
		REQUIRE(Fixture.Cards(C_SURFACE_PAGE::DocumentA).size() == 1);
	}
	for (const bool bConnected : { false, true })
	{
		CAPTURE(bConnected);
		// 서브클래스가 쓰는 상태는 픽스처(창 파괴)보다 오래 살아야 한다.
		S_INJECT Inject{};
		C_SURFACE_PAGE Fixture;
		if (bConnected) { type_text(Fixture.Hwnd(), L"x"); }
		Fixture.Ime.Start(Fixture.Hwnd());
		Fixture.Ime.Preedit(Fixture.Hwnd(), L"ㅎ");
		Fixture.Ime.SetResult(L"한");
		// 카드 목록은 세션 해제 뒤, 편집기보다 먼저 파괴된다 - 그때는 통지가 끊겨 있어야 한다.
		Inject.hTarget = Fixture.Hwnd();
		Inject.uTrigger = WM_DESTROY;
		REQUIRE(::SetWindowSubclass(Fixture.Page().CardListHwnd(), &inject_result_subclass, 9,
			reinterpret_cast<DWORD_PTR>(&Inject)));
		REQUIRE(Fixture.Page().Cleanup());
		REQUIRE(Inject.bFired);
		REQUIRE(Inject.bTargetAlive);
		REQUIRE(Fixture.Cards().size() == (bConnected ? 1u : 0u));
		Fixture.Open(C_SURFACE_PAGE::DocumentB);
		REQUIRE(Fixture.Text() == "");
		REQUIRE_FALSE(Fixture.Editor().IsComposing());
		REQUIRE(Fixture.Cards(C_SURFACE_PAGE::DocumentB).empty());
	}
}

// 대응 원본 없음. 측정 M4.4(Ctrl+M/I/Space 무효)와 지시서 J5.
TEST_CASE("W5 control key characters insert nothing", "[W5-surface]")
{
	C_SURFACE Surface;
	const HWND hEditor = Surface.Hwnd();
	Surface.Editor.LoadText(L"ab", 1);
	struct S_KEY { UINT nKey; unsigned nModifiers; wchar_t ch; };
	const S_KEY Keys[] = {
		{ 'M', KEY_CTRL, 0x0D }, { 'M', KEY_CTRL | KEY_SHIFT, 0x0D },
		{ 'I', KEY_CTRL, 0x09 }, { 'I', KEY_CTRL | KEY_SHIFT, 0x09 },
		{ VK_SPACE, KEY_CTRL, 0x20 }, { 'K', KEY_CTRL, 0x0B },
		{ VK_ESCAPE, 0, 0x1B }, { 'A', 0, 0x01 } };
	for (const S_KEY& Key : Keys)
	{
		CAPTURE(Key.nKey, Key.nModifiers, static_cast<int>(Key.ch));
		press(hEditor, Key.nKey, Key.nModifiers, Key.ch);
		REQUIRE(Surface.Text() == "ab");
		REQUIRE(Surface.Seen.empty());
	}
	send_char(hEditor, 0x7F);
	REQUIRE(Surface.Text() == "ab");
	REQUIRE(Surface.Seen.empty());
	REQUIRE(Surface.Editor.CursorPosition() == 1);
	REQUIRE(can_undo(hEditor) == 0);
}

// 대응 원본 없음. 측정 M1.2 S13b/S03(Shift+Enter 는 U+2028 병합, Enter 는 별도 단계)와 J6.
TEST_CASE("W5 shift enter with both messages is one step", "[W5-surface]")
{
	C_SURFACE Surface;
	const HWND hEditor = Surface.Hwnd();
	Surface.Editor.LoadText(L"a", 1);
	press(hEditor, VK_RETURN, KEY_SHIFT, L'\r');
	REQUIRE(Surface.Text() == esc(L"a\n"));
	REQUIRE(Surface.Editor.CursorPosition() == 2);
	const S_SEEN Inserted = Surface.TakeOne();
	REQUIRE(Inserted.eSource == E_SOURCE::None);
	REQUIRE(Surface.Editor.Undo());
	REQUIRE(Surface.Text() == "a");
	REQUIRE(can_undo(hEditor) == 0);
	// 키다운만으로는 아무것도 넣지 않는다(삽입 지점은 WM_CHAR 하나다).
	press(hEditor, VK_RETURN);
	press(hEditor, VK_RETURN, KEY_SHIFT);
	REQUIRE(Surface.Text() == "a");

	Surface.Editor.LoadText(L"", 0);
	type_text(hEditor, L"ab");
	press(hEditor, VK_RETURN, KEY_SHIFT, L'\r');
	type_text(hEditor, L"cd");
	REQUIRE(Surface.Text() == esc(L"ab\ncd"));
	REQUIRE(Surface.Editor.Undo());
	REQUIRE(Surface.Text() == "");
	REQUIRE(can_undo(hEditor) == 0);
}

// 대응 원본 없음. 측정 M6(짝 없는 서로게이트는 원본 저장에서 사라진다)와 J7.
TEST_CASE("W5 pasted unpaired surrogate keeps the draft", "[W5-surface]")
{
	{
		C_SURFACE_PAGE Fixture;
		type_text(Fixture.Hwnd(), L"x");
		Fixture.Paste(L"a\xD800" L"b");
		REQUIRE(Fixture.Text() == "xab");
		const auto Session = Fixture.Session();
		REQUIRE(Session);
		REQUIRE(Session->sText == "xab");
	}
	{
		C_SURFACE_PAGE Fixture;
		Fixture.Paste(L"a\xD800" L"b");
		REQUIRE(Fixture.Text() == "ab");
		REQUIRE(Fixture.Card().sBody == "ab");
	}
}

// 대응 원본 없음. 지시서 N1(결과만 실린 메시지는 조합을 비우고 통지한다).
TEST_CASE("W5 result only ime message creates the card at once", "[W5-surface][WTL-CAP-TI-005]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	Fixture.Ime.Start(hEditor);
	Fixture.Ime.Preedit(hEditor, L"하");
	Fixture.Ime.Commit(hEditor, L"한");
	// ENDCOMPOSITION 을 보내기 전에 이미 카드가 있어야 한다.
	REQUIRE(Fixture.Card().sBody == to_utf8(L"한"));
	REQUIRE_FALSE(Fixture.Editor().IsComposing());
	REQUIRE(Fixture.Editor().Preedit().empty());
}

// 대응 원본 없음. 지시서 N5(창 안 포커스 이동은 옛 카드에 확정)와 §4(포커스 되뺏기 금지).
TEST_CASE("W5 focus moved to the list while composing commits to the old card", "[W5-surface][WTL-CAP-TI-005]")
{
	// 확정 요청을 받은 IME 가 결과를 동기로 돌려주는 상황이다. 요청이 없으면 결과도 없다.
	for (const bool bConnected : { true, false })
	{
		CAPTURE(bConnected);
		C_SURFACE_PAGE Fixture;
		const HWND hEditor = Fixture.Hwnd();
		::SetFocus(hEditor);
		if (bConnected) { type_text(hEditor, L"x"); }
		Fixture.Ime.Start(hEditor);
		Fixture.Ime.Preedit(hEditor, L"ㅎ");
		std::vector<DWORD> Requests;
		Fixture.Editor().SetImeNotifier([&Fixture, &Requests](HWND _hWnd, DWORD _nIndex)
			{
				Requests.push_back(_nIndex);
				Fixture.Ime.Commit(_hWnd, L"한");
				Fixture.Ime.End(_hWnd);
			});
		::SetFocus(Fixture.Page().CardListHwnd());
		REQUIRE(Requests == std::vector<DWORD>{ CPS_COMPLETE });
		Fixture.Editor().SetImeNotifier({});
		REQUIRE(::GetFocus() == Fixture.Page().CardListHwnd());
		const std::wstring sExpected = bConnected ? L"x한" : L"한";
		REQUIRE(Fixture.Cards().size() == 1);
		const auto Session = Fixture.Session();
		REQUIRE(Session);
		REQUIRE(Session->sText == to_utf8(sExpected));
		REQUIRE(Fixture.Text() == esc(sExpected));
	}
}

// 대응 원본 없음. 지시서 §3.5·§3.7(누르기는 확정 요청, 창 밖으로 나가는 포커스는 요청 없음, 본문 교체는 취소).
TEST_CASE("W5 composition requests follow press focus and load", "[W5-surface][WTL-CAP-TI-005]")
{
	C_SURFACE Surface;
	const HWND hEditor = Surface.Hwnd();
	const TestWindow Other(pynote::harness::TestWindowOptions{ L"W5 other", 200, 200, true });
	std::vector<DWORD> Requests;
	Surface.Editor.SetImeNotifier([&Requests](HWND, DWORD _nIndex) { Requests.push_back(_nIndex); });
	Surface.Editor.LoadText(L"ab", 1);
	::SetFocus(hEditor);
	mouse_down(hEditor, POINT{ 20, 20 });
	mouse_up(hEditor, POINT{ 20, 20 });
	REQUIRE(Requests.empty());

	Surface.Ime.Start(hEditor);
	Surface.Ime.Preedit(hEditor, L"ㅎ");
	mouse_down(hEditor, POINT{ 20, 20 });
	mouse_up(hEditor, POINT{ 20, 20 });
	REQUIRE(Requests == std::vector<DWORD>{ CPS_COMPLETE });
	::SendMessageW(hEditor, WM_LBUTTONDBLCLK, MK_LBUTTON, pack_point(POINT{ 20, 20 }));
	mouse_up(hEditor, POINT{ 20, 20 });
	REQUIRE(Requests == std::vector<DWORD>{ CPS_COMPLETE, CPS_COMPLETE });

	Requests.clear();
	::SetFocus(Other.hwnd());
	REQUIRE(::GetFocus() == Other.hwnd());
	REQUIRE(Requests.empty());
	Surface.Editor.LoadText(L"c", 0);
	REQUIRE(Requests == std::vector<DWORD>{ CPS_CANCEL });
}

// 대응 원본 없음. 측정 M9.1(모든 본문 변경이 초안에 닿는다).
TEST_CASE("W5 delete cut undo and ime commit reach the draft immediately", "[W5-surface][WTL-CAP-FI-082]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	Fixture.Paste(L"abcd");
	const auto require_draft = [&Fixture](const std::wstring& _sExpected)
		{
			CAPTURE(esc(_sExpected));
			REQUIRE(Fixture.Text() == esc(_sExpected));
			const auto Session = Fixture.Session();
			REQUIRE(Session);
			REQUIRE(Session->sText == to_utf8(_sExpected));
			REQUIRE(Session->nCursorPositionQchar ==
				static_cast<std::int64_t>(Fixture.Editor().CursorPosition()));
		};
	press(hEditor, VK_HOME);
	press(hEditor, VK_DELETE);
	require_draft(L"bcd");
	press(hEditor, VK_END);
	press(hEditor, VK_BACK, 0, 0x08);
	require_draft(L"bc");
	::SendMessageW(hEditor, EM_SETSEL, 0, 1);
	press(hEditor, 'X', KEY_CTRL, 0x18);
	require_draft(L"c");
	undo_key(hEditor);
	require_draft(L"bc");
	redo_key(hEditor);
	require_draft(L"c");
	press(hEditor, VK_END);
	Fixture.Ime.Start(hEditor);
	Fixture.Ime.Commit(hEditor, L"한");
	Fixture.Ime.End(hEditor);
	require_draft(L"c한");
	::SendMessageW(hEditor, EM_SETSEL, 0, 1);
	::SendMessageW(hEditor, WM_CLEAR, 0, 0);
	require_draft(L"한");
}

// 대응 원본 없음. 측정 M7/M9.3(확정+조합 메시지에서는 카드가 생기지 않는다).
TEST_CASE("W5 commit with preedit in one message defers creation until the closing commit", "[W5-surface][WTL-CAP-TI-005]")
{
	{
		C_SURFACE_PAGE Fixture;
		const HWND hEditor = Fixture.Hwnd();
		Fixture.Ime.Start(hEditor);
		Fixture.Ime.Preedit(hEditor, L"한");
		Fixture.Ime.CommitAndPreedit(hEditor, L"한", L"ㄱ");
		REQUIRE(Fixture.Cards().empty());
		REQUIRE(Fixture.Editor().IsComposing());
		REQUIRE(Fixture.Text() == esc(L"한"));
		REQUIRE(esc(window_text(hEditor)) == esc(L"한"));
		Fixture.Ime.Preedit(hEditor, L"글");
		REQUIRE(Fixture.Cards().empty());
		Fixture.Ime.Commit(hEditor, L"글");
		Fixture.Ime.End(hEditor);
		REQUIRE(Fixture.Card().sBody == to_utf8(L"한글"));
	}
	{
		C_SURFACE Surface;
		const HWND hEditor = Surface.Hwnd();
		Surface.Ime.Start(hEditor);
		Surface.Ime.Preedit(hEditor, L"한");
		REQUIRE(Surface.Seen.empty());
		Surface.Ime.CommitAndPreedit(hEditor, L"한", L"ㄱ");
		const S_SEEN Seen = Surface.TakeOne();
		REQUIRE(Seen.bComposing);
		REQUIRE(Seen.eSource == E_SOURCE::Typing);
		REQUIRE(Seen.nAdded == 1);
		REQUIRE(esc(Seen.sText) == esc(L"한"));
		Surface.Ime.Commit(hEditor, L"글");
		const S_SEEN Closing = Surface.TakeOne();
		REQUIRE_FALSE(Closing.bComposing);
	}
}

// 대응 원본 없음. 지시서 §3.7(ENDCOMPOSITION 뒤에 온 결과도 확정한다).
TEST_CASE("W5 ime result after end composition still commits", "[W5-surface][WTL-CAP-TI-005]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	Fixture.Ime.Start(hEditor);
	Fixture.Ime.Preedit(hEditor, L"ㅎ");
	Fixture.Ime.End(hEditor);
	REQUIRE_FALSE(Fixture.Editor().IsComposing());
	REQUIRE(Fixture.Cards().empty());
	Fixture.Ime.Commit(hEditor, L"한");
	REQUIRE(Fixture.Card().sBody == to_utf8(L"한"));
	REQUIRE(Fixture.Text() == esc(L"한"));
}

// 대응 원본 없음. 측정 M1.2 S12f, M7(조합 시작이 선택을 별도 단계로 지운다).
TEST_CASE("W5 preedit over a selection erases it as its own step", "[W5-surface][WTL-CAP-TI-005]")
{
	C_SURFACE Surface;
	const HWND hEditor = Surface.Hwnd();
	Surface.Editor.LoadText(L"abcdef", 0);
	::SendMessageW(hEditor, EM_SETSEL, 1, 3);
	Surface.Ime.Start(hEditor);
	Surface.Ime.Preedit(hEditor, L"ㅎ");
	const S_SEEN Erased = Surface.TakeOne();
	REQUIRE(Erased.eSource == E_SOURCE::None);
	REQUIRE(Erased.nAdded == 0);
	REQUIRE(esc(Erased.sText) == "adef");
	Surface.Ime.Commit(hEditor, L"한");
	Surface.Ime.End(hEditor);
	REQUIRE(Surface.Text() == esc(L"a한def"));
	REQUIRE(Surface.Editor.Undo());
	REQUIRE(Surface.Text() == "adef");
	REQUIRE(Surface.Editor.Undo());
	REQUIRE(Surface.Text() == "abcdef");
	REQUIRE(can_undo(hEditor) == 0);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_first_input_state_rows[whitespace]
// 와 측정 M9.3(공백뿐이면 카드가 없고 다음 글자가 전체를 만든다).
TEST_CASE("W5 whitespace then letter creates one card with the whole text", "[W5-surface][WTL-CAP-FI-080][WTL-CAP-FI-081][WTL-CAP-NC-002]")
{
	{
		C_SURFACE_PAGE Fixture;
		const HWND hEditor = Fixture.Hwnd();
		type_text(hEditor, L" \r\t");
		REQUIRE(Fixture.Text() == esc(L" \n\t"));
		REQUIRE(Fixture.Cards().empty());
		type_text(hEditor, L"a");
		REQUIRE(Fixture.Card().sBody == " \n\ta");
	}
	{
		C_SURFACE_PAGE Fixture;
		Fixture.Paste(L" \n\t");
		REQUIRE(Fixture.Text() == esc(L" \n\t"));
		REQUIRE(Fixture.Cards().empty());
		REQUIRE_FALSE(Fixture.Session());
	}
}

// 대응 원본 없음. 측정 M1.2 S15 와 capability TI-007(다른 카드·빈 편집면 적재는 undo 를 비운다).
TEST_CASE("W5 card switch clears undo", "[W5-surface][WTL-CAP-TI-007][WTL-CAP-FI-080]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	type_text(hEditor, L"x");
	const std::string sFirst = Fixture.Card().sId;
	REQUIRE(can_undo(hEditor) != 0);
	REQUIRE(Fixture.Page().RequestLeave() != app::E_LEAVE_RESULT::Denied);
	REQUIRE(Fixture.Text() == "");
	REQUIRE(can_undo(hEditor) == 0);
	type_text(hEditor, L"y");
	REQUIRE(Fixture.Cards().size() == 2);
	REQUIRE(can_undo(hEditor) != 0);
	REQUIRE(Fixture.Page().RevealCard(sFirst));
	REQUIRE(Fixture.Page().OpenSelectedCard());
	REQUIRE(Fixture.Text() == "x");
	REQUIRE(can_undo(hEditor) == 0);
	REQUIRE_FALSE(Fixture.Editor().Undo());
	REQUIRE_FALSE(Fixture.Editor().Redo());
	undo_key(hEditor);
	REQUIRE(Fixture.Text() == "x");
}

// 대응 원본 없음. 지시서 §2 규칙 4·§3.7(적재는 undo/redo·조합을 비우고 통지하지 않는다).
TEST_CASE("W5 load text clears undo redo and composition without notifying", "[W5-surface][WTL-CAP-TI-007]")
{
	C_SURFACE Surface;
	const HWND hEditor = Surface.Hwnd();
	type_text(hEditor, L"ab");
	Surface.Seen.clear();
	Surface.Editor.LoadText(L"new", 1);
	REQUIRE(Surface.Seen.empty());
	REQUIRE(Surface.Text() == "new");
	REQUIRE(Surface.Selection() == std::pair<std::size_t, std::size_t>(1, 1));
	REQUIRE(can_undo(hEditor) == 0);
	REQUIRE_FALSE(Surface.Editor.Undo());
	undo_key(hEditor);
	REQUIRE(Surface.Text() == "new");

	type_text(hEditor, L"d");
	REQUIRE(Surface.Editor.Undo());
	Surface.Seen.clear();
	Surface.Editor.LoadText(L"two", 0);
	REQUIRE_FALSE(Surface.Editor.Redo());
	redo_key(hEditor);
	REQUIRE(Surface.Text() == "two");
	REQUIRE(Surface.Seen.empty());

	Surface.Ime.Start(hEditor);
	Surface.Ime.Preedit(hEditor, L"ㅎ");
	Surface.Editor.LoadText(L"three", 0);
	REQUIRE_FALSE(Surface.Editor.IsComposing());
	REQUIRE(Surface.Editor.Preedit().empty());
	Surface.Ime.Cancel(hEditor);
	Surface.Ime.End(hEditor);
	REQUIRE(Surface.Text() == "three");
	REQUIRE(Surface.Seen.empty());
}

// 대응 원본 없음. 측정 M9.2/M9.3 과 capability TI-021(Ctrl/Alt/Win 입력은 직접 입력이 아니다).
TEST_CASE("W5 modified typed characters are not typing", "[W5-surface][WTL-CAP-TI-021]")
{
	{
		C_SURFACE Surface;
		const HWND hEditor = Surface.Hwnd();
		struct S_INPUT { wchar_t ch; unsigned nModifiers; E_SOURCE eSource; };
		const S_INPUT Inputs[] = {
			{ L'a', 0, E_SOURCE::Typing }, { L' ', 0, E_SOURCE::Typing }, { L'A', KEY_SHIFT, E_SOURCE::Typing },
			{ L'e', KEY_CTRL | KEY_ALT, E_SOURCE::None }, { L'b', KEY_ALT, E_SOURCE::None },
			{ L'w', KEY_WIN, E_SOURCE::None }, { L'\t', 0, E_SOURCE::None }, { L'\r', 0, E_SOURCE::None },
			{ 0x00A0, 0, E_SOURCE::None }, { 0x200B, 0, E_SOURCE::None }, { 0xE000, 0, E_SOURCE::None },
			{ 0x0378, 0, E_SOURCE::None }, { 0x3000, 0, E_SOURCE::None }, { L'한', 0, E_SOURCE::Typing } };
		std::size_t nLength = 0;
		for (const S_INPUT& Input : Inputs)
		{
			CAPTURE(static_cast<int>(Input.ch), Input.nModifiers);
			send_char(hEditor, Input.ch, Input.nModifiers);
			++nLength;
			const S_SEEN Seen = Surface.TakeOne();
			REQUIRE(Seen.eSource == Input.eSource);
			REQUIRE(Seen.nAdded == 1);
			REQUIRE(Surface.Editor.CursorPosition() == nLength);
		}
	}
	{
		C_SURFACE_PAGE Fixture;
		const HWND hEditor = Fixture.Hwnd();
		press(hEditor, 'E', KEY_CTRL | KEY_ALT, L'e');
		send_char(hEditor, 0x200B);
		REQUIRE(Fixture.Text() == esc(L"e\u200B"));
		REQUIRE(Fixture.Cards().empty());
		type_text(hEditor, L"a");
		const auto Card = Fixture.Card();
		REQUIRE(Card.sBody == to_utf8(L"e\u200Ba"));
		REQUIRE(Card.eSource == domain::E_CARD_SOURCE::Typing);
	}
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_source_flag_is_scoped_after_failed_insertion
//            tests/ui/test_single_editor_surface.py::test_first_event_source_does_not_become_mixed
TEST_CASE("W5 creation source does not leak from a failed or prior insertion", "[W5-surface][WTL-CAP-NC-005][WTL-CAP-NC-004]")
{
	for (const bool bPasteFirst : { true, false })
	{
		CAPTURE(bPasteFirst);
		C_SURFACE_PAGE Fixture;
		const HWND hEditor = Fixture.Hwnd();
		REQUIRE(Fixture.Database().Execute(
			"CREATE TRIGGER w5_fail_card BEFORE INSERT ON cards BEGIN SELECT RAISE(ABORT, 'w5'); END;"));
		if (bPasteFirst) { Fixture.Paste(L"p"); }
		else { type_text(hEditor, L"t"); }
		REQUIRE(Fixture.Cards().empty());
		REQUIRE(Fixture.Database().Execute("DROP TRIGGER w5_fail_card;"));
		if (bPasteFirst) { type_text(hEditor, L"t"); }
		else { Fixture.Paste(L"p"); }
		if (bPasteFirst)
		{
			require_creation_sources(Fixture, Fixture.Card(), domain::E_CARD_SOURCE::Typing,
				domain::E_CAPTURE_OPERATION_SOURCE::Typing, domain::E_EVENT_SOURCE::Typing);
		}
		else
		{
			require_creation_sources(Fixture, Fixture.Card(), domain::E_CARD_SOURCE::Paste,
				domain::E_CAPTURE_OPERATION_SOURCE::Paste, domain::E_EVENT_SOURCE::Paste);
		}
	}
	C_SURFACE_PAGE Fixture;
	type_text(Fixture.Hwnd(), L"a");
	Fixture.Paste(L"b");
	REQUIRE(Fixture.Card().eSource == domain::E_CARD_SOURCE::Typing);
	REQUIRE(Fixture.Text() == "ab");
}

// 대응 원본 없음. 지시서 §3.2(상위 서로게이트는 짝이 올 때까지 보류)와 capability TI-003.
TEST_CASE("W5 surrogate pair arrives as two char messages", "[W5-surface][WTL-CAP-TI-003]")
{
	C_SURFACE_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	send_char(hEditor, 0xD83D);
	REQUIRE(Fixture.Text() == "");
	REQUIRE(Fixture.Cards().empty());
	REQUIRE(can_undo(hEditor) == 0);
	send_char(hEditor, 0xDE00);
	REQUIRE(Fixture.Text() == esc(L"\U0001F600"));
	REQUIRE(Fixture.Editor().CursorPosition() == 2);
	const auto Card = Fixture.Card();
	REQUIRE(Card.sBody == to_utf8(L"\U0001F600"));
	REQUIRE(Card.eSource == domain::E_CARD_SOURCE::Typing);
	press(hEditor, VK_BACK, 0, 0x08);
	REQUIRE(Fixture.Text() == "");
}

// 대응 원본 없음. 지시서 §3.1(사용자 조작 하나에 통지 한 번, 무변화는 통지 없음).
TEST_CASE("W5 each editing operation notifies exactly once", "[W5-surface][WTL-CAP-FI-082]")
{
	C_SURFACE Surface;
	const HWND hEditor = Surface.Hwnd();
	const auto require_one = [&Surface](E_SOURCE _eSource, std::size_t _nAdded, const std::wstring& _sText)
		{
			CAPTURE(esc(_sText), _nAdded);
			const S_SEEN Seen = Surface.TakeOne();
			REQUIRE(Seen.eSource == _eSource);
			REQUIRE(Seen.nAdded == _nAdded);
			REQUIRE(esc(Seen.sText) == esc(_sText));
		};
	type_text(hEditor, L"a");
	require_one(E_SOURCE::Typing, 1, L"a");
	press(hEditor, VK_BACK, 0, 0x08);
	require_one(E_SOURCE::None, 0, L"");
	press(hEditor, VK_BACK, 0, 0x08);
	REQUIRE(Surface.Seen.empty());

	Surface.Editor.LoadText(L"abc", 0);
	press(hEditor, VK_DELETE);
	require_one(E_SOURCE::None, 0, L"bc");
	press(hEditor, VK_END);
	press(hEditor, VK_DELETE);
	press(hEditor, VK_LEFT);
	press(hEditor, VK_HOME);
	press(hEditor, 'A', KEY_CTRL, 0x01);
	Surface.Editor.SetCursorPosition(1);
	Surface.Editor.SelectAll();
	::SendMessageW(hEditor, EM_SETSEL, 1, 1);
	REQUIRE(Surface.Seen.empty());

	REQUIRE(Surface.Editor.InsertText(L"xy", E_SOURCE::Paste));
	require_one(E_SOURCE::Paste, 2, L"bxyc");
	::SendMessageW(hEditor, EM_SETSEL, 0, 4);
	REQUIRE(Surface.Editor.InsertText(L"z", E_SOURCE::Typing));
	require_one(E_SOURCE::Typing, 1, L"z");
	set_clipboard_text(Surface.Host(), L"a\r\nb");
	::SendMessageW(hEditor, WM_PASTE, 0, 0);
	require_one(E_SOURCE::Paste, 3, L"za\nb");
	set_clipboard_text(Surface.Host(), L"");
	::SendMessageW(hEditor, WM_PASTE, 0, 0);
	REQUIRE(Surface.Seen.empty());

	::SendMessageW(hEditor, EM_SETSEL, 0, -1);
	press(hEditor, VK_DELETE);
	require_one(E_SOURCE::None, 0, L"");
	undo_key(hEditor);
	require_one(E_SOURCE::None, 4, L"za\nb");
	redo_key(hEditor);
	require_one(E_SOURCE::None, 0, L"");
	type_text(hEditor, L"\t");
	require_one(E_SOURCE::None, 1, L"\t");

	// 처리기가 통지 안에서 다시 적재해도 멤버 상태가 어긋나지 않는다.
	int nReentries = 0;
	Surface.Editor.SetContentChangedHandler([&Surface, &nReentries](const auto&)
		{
			++nReentries;
			Surface.Editor.LoadText(L"reloaded", 0);
		});
	type_text(hEditor, L"q");
	REQUIRE(nReentries == 1);
	REQUIRE(Surface.Text() == "reloaded");
	REQUIRE(Surface.Editor.CursorPosition() == 0);
	REQUIRE(can_undo(hEditor) == 0);
}

// 대응 원본 없음. 측정 M4.1(이동·Delete 는 그래핌 단위, Backspace 는 코드 포인트 단위).
TEST_CASE("W5 arrows and delete use grapheme clusters and backspace a code point", "[W5-surface][WTL-CAP-TI-003][WTL-CAP-FI-082]")
{
	C_SURFACE Surface;
	const HWND hEditor = Surface.Hwnd();
	struct S_CLUSTER
	{
		std::wstring sCluster;
		std::vector<std::size_t> Stops;
		std::wstring sAfterDelete;
		std::wstring sAfterBackspace;
	};
	const S_CLUSTER Clusters[] = {
		{ L"\U0001F600", { 0, 1, 3, 4 }, L"ab", L"ab" },
		{ L"e\u0301", { 0, 1, 3, 4 }, L"ab", L"aeb" },
		{ L"\U0001F468\u200D\U0001F469\u200D\U0001F467", { 0, 1, 9, 10 }, L"ab",
			L"a\U0001F468\u200D\U0001F469\u200Db" },
		{ L"\U0001F44D\U0001F3FD", { 0, 1, 5, 6 }, L"ab", L"a\U0001F44Db" },
		{ L"\U0001F1F0\U0001F1F7\U0001F1FA\U0001F1F8", { 0, 1, 5, 9, 10 }, L"a\U0001F1FA\U0001F1F8b",
			L"a\U0001F1F0\U0001F1F7\U0001F1FAb" },
		{ L"1\uFE0F\u20E3", { 0, 1, 4, 5 }, L"ab", L"a1\uFE0Fb" },
		{ L"\u1112\u1161\u11AB", { 0, 1, 4, 5 }, L"ab", L"a\u1112\u1161b" },
		{ L"\u314E\u314F\u3134", { 0, 1, 2, 3, 4, 5 }, L"a\u314F\u3134b", L"a\u314E\u314Fb" },
		{ L"\u2764\uFE0F", { 0, 1, 3, 4 }, L"ab", L"a\u2764b" } };
	for (const S_CLUSTER& Cluster : Clusters)
	{
		const std::wstring sText = L"a" + Cluster.sCluster + L"b";
		CAPTURE(esc(sText));
		Surface.Editor.LoadText(sText, 0);
		for (std::size_t nIndex = 1; nIndex < Cluster.Stops.size(); ++nIndex)
		{
			press(hEditor, VK_RIGHT);
			REQUIRE(Surface.Editor.CursorPosition() == Cluster.Stops[nIndex]);
		}
		for (std::size_t nIndex = Cluster.Stops.size() - 1; nIndex > 0; --nIndex)
		{
			press(hEditor, VK_LEFT);
			REQUIRE(Surface.Editor.CursorPosition() == Cluster.Stops[nIndex - 1]);
		}
		Surface.Editor.SetCursorPosition(1);
		press(hEditor, VK_DELETE);
		REQUIRE(Surface.Text() == esc(Cluster.sAfterDelete));
		Surface.Editor.LoadText(sText, 1 + Cluster.sCluster.size());
		press(hEditor, VK_BACK, 0, 0x08);
		REQUIRE(Surface.Text() == esc(Cluster.sAfterBackspace));
	}
}

// 대응 원본 없음. 측정 M4.2/M4.3/M4.4(시각 행 이동, 선호 x, 낱말 이동, 페이지 이동).
TEST_CASE("W5 visual line navigation wrap and page keys", "[W5-surface][WTL-CAP-FI-082]")
{
	using S_PAIR = std::pair<std::size_t, std::size_t>;
	C_SURFACE Surface(true, 500, 300);
	const HWND hEditor = Surface.Hwnd();
	// 같은 글자만 써서 선호 x 가 글꼴과 무관하게 같은 열이 되게 한다.
	Surface.Editor.LoadText(L"aaaaaaaa\naa\naaaaaaaaaa\n\naaaaaa", 6);
	Surface.Editor.Render();
	for (const std::size_t nExpected : { 11u, 18u, 23u, 30u })
	{
		press(hEditor, VK_DOWN);
		REQUIRE(Surface.Editor.CursorPosition() == nExpected);
	}
	press(hEditor, VK_DOWN);
	REQUIRE(Surface.Selection() == S_PAIR(30, 30));
	for (const std::size_t nExpected : { 23u, 18u, 11u, 6u })
	{
		press(hEditor, VK_UP);
		REQUIRE(Surface.Editor.CursorPosition() == nExpected);
	}
	press(hEditor, VK_UP);
	REQUIRE(Surface.Selection() == S_PAIR(6, 6));
	press(hEditor, VK_UP, KEY_SHIFT);
	REQUIRE(Surface.Selection() == S_PAIR(6, 0));
	press(hEditor, VK_UP);
	REQUIRE(Surface.Selection() == S_PAIR(6, 0));
	Surface.Editor.SetCursorPosition(27);
	press(hEditor, VK_DOWN, KEY_SHIFT);
	REQUIRE(Surface.Selection() == S_PAIR(27, 30));
	// 다른 조작은 선호 x 를 버린다.
	Surface.Editor.SetCursorPosition(6);
	press(hEditor, VK_LEFT);
	press(hEditor, VK_DOWN);
	REQUIRE(Surface.Editor.CursorPosition() == 11);
	press(hEditor, VK_DOWN);
	REQUIRE(Surface.Editor.CursorPosition() == 17);
	press(hEditor, VK_HOME);
	REQUIRE(Surface.Editor.CursorPosition() == 12);
	press(hEditor, VK_END);
	REQUIRE(Surface.Editor.CursorPosition() == 22);
	press(hEditor, VK_END, KEY_CTRL);
	REQUIRE(Surface.Editor.CursorPosition() == 30);
	press(hEditor, VK_HOME, KEY_CTRL | KEY_SHIFT);
	REQUIRE(Surface.Selection() == S_PAIR(30, 0));
	press(hEditor, VK_RIGHT);
	REQUIRE(Surface.Selection() == S_PAIR(30, 30));
	::SendMessageW(hEditor, EM_SETSEL, 2, 6);
	press(hEditor, VK_LEFT);
	REQUIRE(Surface.Selection() == S_PAIR(2, 2));

	Surface.Editor.LoadText(L"foo, bar  baz", 0);
	for (const std::size_t nExpected : { 3u, 5u, 10u, 13u })
	{
		press(hEditor, VK_RIGHT, KEY_CTRL);
		REQUIRE(Surface.Editor.CursorPosition() == nExpected);
	}
	for (const std::size_t nExpected : { 10u, 5u, 3u, 0u })
	{
		press(hEditor, VK_LEFT, KEY_CTRL);
		REQUIRE(Surface.Editor.CursorPosition() == nExpected);
	}
	press(hEditor, VK_END);
	press(hEditor, VK_BACK, KEY_CTRL, 0x7F);
	REQUIRE(Surface.Text() == "foo, bar  ");
	press(hEditor, VK_HOME);
	press(hEditor, VK_DELETE, KEY_CTRL);
	REQUIRE(Surface.Text() == ", bar  ");
	REQUIRE(Surface.Editor.Undo());
	REQUIRE(Surface.Text() == "foo, bar  ");

	// 공백에서 접힌 행의 End 는 접힘 공백 앞이다.
	std::wstring sWords;
	for (int nIndex = 0; nIndex < 60; ++nIndex) { sWords += L"aaa "; }
	Surface.Editor.LoadText(sWords, 0);
	Surface.Editor.Render();
	REQUIRE(Surface.Editor.VisualLineCount() > 1u);
	press(hEditor, VK_END);
	const std::size_t nEnd = Surface.Editor.CursorPosition();
	CAPTURE(nEnd);
	REQUIRE(nEnd > 0u);
	REQUIRE(nEnd < sWords.size());
	REQUIRE(sWords[nEnd] == L' ');
	REQUIRE(Surface.Point(nEnd).y == Surface.Point(0).y);
	REQUIRE(Surface.Point(nEnd + 1).y > Surface.Point(0).y);
	press(hEditor, VK_HOME);
	REQUIRE(Surface.Editor.CursorPosition() == 0);
	press(hEditor, VK_DOWN);
	REQUIRE(Surface.Editor.CursorPosition() == nEnd + 1);
	press(hEditor, VK_UP);
	REQUIRE(Surface.Editor.CursorPosition() == 0);
	Surface.Editor.LoadText(std::wstring(400, L'a'), 0);
	Surface.Editor.Render();
	REQUIRE(Surface.Editor.VisualLineCount() > 1u);

	std::wstring sLines = L"a";
	for (int nIndex = 1; nIndex < 200; ++nIndex) { sLines += L"\na"; }
	Surface.Editor.LoadText(sLines, 0);
	Surface.Editor.Render();
	const float fHeightDip = static_cast<float>(Surface.Client().cy) * 96.0f /
		static_cast<float>(::GetDpiForWindow(hEditor));
	const float fLineDip = Surface.Editor.LineHeightDip();
	CAPTURE(fHeightDip, fLineDip);
	REQUIRE(fLineDip > 0.0f);
	const auto nStep = static_cast<std::size_t>((std::max)(1.0f, std::floor(fHeightDip / fLineDip)));
	REQUIRE(Surface.Editor.PageLines() ==
		static_cast<int>((std::max)(1.0f, std::floor((fHeightDip - 32.0f) / fLineDip))));
	press(hEditor, VK_NEXT);
	REQUIRE(Surface.Editor.CursorPosition() == 2 * nStep);
	REQUIRE(Surface.Editor.FirstVisibleLine() == nStep);
	press(hEditor, VK_NEXT);
	REQUIRE(Surface.Editor.CursorPosition() == 4 * nStep);
	REQUIRE(Surface.Editor.FirstVisibleLine() == 2 * nStep);
	press(hEditor, VK_PRIOR);
	REQUIRE(Surface.Editor.CursorPosition() == 2 * nStep);
	REQUIRE(Surface.Editor.FirstVisibleLine() == nStep);
}

// 대응 원본 없음. 측정 M6/M4.4(평문 CRLF 복사·잘라내기, 표준 키)와 capability TI-013.
TEST_CASE("W5 copy and cut write plain CRLF text", "[W5-surface][WTL-CAP-TI-013]")
{
	C_SURFACE Surface;
	const HWND hEditor = Surface.Hwnd();
	Surface.Editor.LoadText(L"a\nb\nc", 0);
	set_clipboard_text(Surface.Host(), L"sentinel");
	::SendMessageW(hEditor, WM_COPY, 0, 0);
	::SendMessageW(hEditor, WM_CUT, 0, 0);
	press(hEditor, 'C', KEY_CTRL, 0x03);
	press(hEditor, VK_DELETE, KEY_SHIFT);
	REQUIRE(clipboard_text(Surface.Host()) == std::optional<std::wstring>(L"sentinel"));
	REQUIRE(Surface.Text() == esc(L"a\nb\nc"));

	press(hEditor, 'A', KEY_CTRL, 0x01);
	REQUIRE(Surface.Selection() == std::pair<std::size_t, std::size_t>(0, 5));
	press(hEditor, 'C', KEY_CTRL, 0x03);
	REQUIRE(clipboard_text(Surface.Host()) == std::optional<std::wstring>(L"a\r\nb\r\nc"));
	REQUIRE(non_plain_clipboard_formats(Surface.Host()) == 0);
	set_clipboard_text(Surface.Host(), L"sentinel");
	press(hEditor, VK_INSERT, KEY_CTRL);
	REQUIRE(clipboard_text(Surface.Host()) == std::optional<std::wstring>(L"a\r\nb\r\nc"));

	set_clipboard_text(Surface.Host(), L"sentinel");
	press(hEditor, 'X', KEY_CTRL, 0x18);
	REQUIRE(Surface.Text() == "");
	REQUIRE(clipboard_text(Surface.Host()) == std::optional<std::wstring>(L"a\r\nb\r\nc"));
	REQUIRE(non_plain_clipboard_formats(Surface.Host()) == 0);
	press(hEditor, 'V', KEY_CTRL, 0x16);
	REQUIRE(Surface.Text() == esc(L"a\nb\nc"));
	press(hEditor, VK_BACK, KEY_ALT, 0x08);
	REQUIRE(Surface.Text() == "");
	press(hEditor, VK_BACK, KEY_ALT | KEY_SHIFT, 0x08);
	REQUIRE(Surface.Text() == esc(L"a\nb\nc"));
	undo_key(hEditor);
	press(hEditor, 'Z', KEY_CTRL | KEY_SHIFT, 0x1A);
	REQUIRE(Surface.Text() == esc(L"a\nb\nc"));

	::SendMessageW(hEditor, EM_SETSEL, 0, 1);
	press(hEditor, VK_DELETE, KEY_SHIFT);
	REQUIRE(Surface.Text() == esc(L"\nb\nc"));
	REQUIRE(clipboard_text(Surface.Host()) == std::optional<std::wstring>(L"a"));
	press(hEditor, VK_INSERT, KEY_SHIFT);
	REQUIRE(Surface.Text() == esc(L"a\nb\nc"));

	Surface.Editor.LoadText(L"", 0);
	set_clipboard_text(Surface.Host(), L"x\r\ny\u00A0z");
	REQUIRE(Surface.Editor.Paste());
	REQUIRE(Surface.Text() == esc(L"x\ny z"));
}

// 대응 원본 없음. 측정 M5(클릭·끌기·더블/트리플 클릭·Shift 클릭·선택 안 누르기).
TEST_CASE("W5 mouse click drag and multi click selection", "[W5-surface][WTL-CAP-FI-082]")
{
	using S_PAIR = std::pair<std::size_t, std::size_t>;
	C_SURFACE Surface(true, 600, 300);
	const HWND hEditor = Surface.Hwnd();
	// 행 시작: 0, 18, 35(빈 행), 36. 길이 45.
	Surface.Editor.LoadText(L"foo, bar  baz.qux\nhello world 한글단어\n\nlast line", 0);
	REQUIRE(Surface.Editor.Render());
	const auto Inside = [&Surface](std::size_t _nPosition)
		{
			POINT Result = Surface.Point(_nPosition);
			Result.x += 1;
			return(Result);
		};
	const SIZE Client = Surface.Client();

	click(hEditor, Inside(10));
	REQUIRE(Surface.Selection() == S_PAIR(10, 10));
	POINT NearRight = Surface.Point(11);
	NearRight.x -= 1;
	click(hEditor, NearRight);
	REQUIRE(Surface.Selection() == S_PAIR(11, 11));
	click(hEditor, POINT{ Client.cx - 3, Surface.Point(0).y });
	REQUIRE(Surface.Editor.CursorPosition() == 17);
	click(hEditor, POINT{ 2, Surface.Point(18).y });
	REQUIRE(Surface.Editor.CursorPosition() == 18);
	click(hEditor, POINT{ 2, 2 });
	REQUIRE(Surface.Editor.CursorPosition() == 0);
	click(hEditor, POINT{ Client.cx / 2, Surface.Point(35).y });
	REQUIRE(Surface.Editor.CursorPosition() == 35);
	click(hEditor, POINT{ 20, Client.cy - 3 });
	REQUIRE(Surface.Editor.CursorPosition() == 45);
	REQUIRE(Surface.Editor.PositionFromPoint(Inside(6)) == 6);

	mouse_down(hEditor, Inside(0));
	REQUIRE(::GetCapture() == hEditor);
	mouse_move(hEditor, Inside(4));
	mouse_up(hEditor, Inside(4));
	REQUIRE(::GetCapture() != hEditor);
	REQUIRE(Surface.Selection() == S_PAIR(0, 4));
	mouse_down(hEditor, Inside(10));
	mouse_move(hEditor, POINT{ Client.cx - 3, Surface.Point(0).y });
	mouse_up(hEditor, POINT{ Client.cx - 3, Surface.Point(0).y });
	REQUIRE(Surface.Selection() == S_PAIR(10, 17));
	click(hEditor, Inside(2));
	mouse_down(hEditor, Inside(20));
	mouse_move(hEditor, POINT{ 20, Client.cy - 3 });
	mouse_up(hEditor, POINT{ 20, Client.cy - 3 });
	REQUIRE(Surface.Selection() == S_PAIR(20, 45));

	click(hEditor, Inside(5));
	{
		const C_MODIFIERS Held(KEY_SHIFT);
		mouse_down(hEditor, Inside(12), MK_SHIFT);
		mouse_up(hEditor, Inside(12), MK_SHIFT);
		REQUIRE(Surface.Selection() == S_PAIR(5, 12));
		mouse_down(hEditor, Inside(1), MK_SHIFT);
		mouse_up(hEditor, Inside(1), MK_SHIFT);
		REQUIRE(Surface.Selection() == S_PAIR(5, 1));
	}

	// 선택 안에서 누르면 놓을 때까지 유지하고, 끌면 S1 에서는 아무것도 하지 않는다.
	::SendMessageW(hEditor, EM_SETSEL, 5, 8);
	mouse_down(hEditor, Inside(6));
	REQUIRE(Surface.Selection() == S_PAIR(5, 8));
	mouse_move(hEditor, Inside(14));
	mouse_up(hEditor, Inside(14));
	REQUIRE(Surface.Selection() == S_PAIR(5, 8));
	mouse_down(hEditor, Inside(6));
	mouse_up(hEditor, Inside(6));
	REQUIRE(Surface.Selection() == S_PAIR(6, 6));

	click(hEditor, POINT{ 20, Client.cy - 3 });
	double_click(hEditor, Inside(1));
	REQUIRE(Surface.Selection() == S_PAIR(0, 3));
	double_click(hEditor, Inside(6));
	REQUIRE(Surface.Selection() == S_PAIR(5, 8));
	double_click(hEditor, Inside(3));
	REQUIRE(Surface.Selection() == S_PAIR(3, 4));
	double_click(hEditor, Inside(9));
	REQUIRE(Surface.Selection() == S_PAIR(5, 8));
	double_click(hEditor, Inside(31));
	REQUIRE(Surface.Selection() == S_PAIR(30, 34));

	click(hEditor, POINT{ 20, Client.cy - 3 });
	click(hEditor, Inside(6));
	::SendMessageW(hEditor, WM_LBUTTONDBLCLK, MK_LBUTTON, pack_point(Inside(6)));
	mouse_move(hEditor, Inside(12));
	REQUIRE(Surface.Selection() == S_PAIR(5, 13));
	mouse_move(hEditor, Inside(1));
	REQUIRE(Surface.Selection() == S_PAIR(8, 0));
	mouse_up(hEditor, Inside(1));

	click(hEditor, POINT{ 20, Client.cy - 3 });
	double_click(hEditor, Inside(1));
	click(hEditor, Inside(1));
	REQUIRE(Surface.Selection() == S_PAIR(0, 18));
	click(hEditor, Inside(1));
	REQUIRE(Surface.Selection() == S_PAIR(1, 1));
}

// 대응 원본 없음. 지시서 §3.5(창 밖 끌기는 자동 스크롤, 위 여백 클릭은 첫 보이는 줄).
TEST_CASE("W5 edge drag keeps scrolling while moving and the top inset hits the first visible line", "[W5-surface]")
{
	C_SURFACE Surface(true, 500, 300);
	const HWND hEditor = Surface.Hwnd();
	std::wstring sLines = L"x";
	for (int nIndex = 1; nIndex < 300; ++nIndex) { sLines += L"\nx"; }
	Surface.Editor.LoadText(sLines, 0);
	REQUIRE(Surface.Editor.Render());
	const SIZE Client = Surface.Client();

	mouse_down(hEditor, Surface.Point(0));
	const ULONGLONG nStart = ::GetTickCount64();
	int nMoves = 0;
	// 타이머 주기(50 ms)보다 촘촘히 움직인다.
	while (Surface.Editor.FirstVisibleLine() < 3 && ::GetTickCount64() - nStart < 5000)
	{
		mouse_move(hEditor, POINT{ 20 + (nMoves++ % 2), Client.cy + 30 });
		pynote::harness::drain_messages();
		::Sleep(5);
	}
	mouse_up(hEditor, POINT{ 20, Client.cy + 30 });
	REQUIRE(Surface.Editor.FirstVisibleLine() >= 3);
	REQUIRE(Surface.Editor.Anchor() == 0);
	const std::size_t nStopped = Surface.Editor.FirstVisibleLine();
	::Sleep(120);
	pynote::harness::drain_messages();
	REQUIRE(Surface.Editor.FirstVisibleLine() == nStopped);

	Surface.Editor.SetCursorPosition(598);
	const std::size_t nBottom = Surface.Editor.FirstVisibleLine();
	REQUIRE(nBottom > 20);
	// 위쪽은 첫 줄이 온전히 보이므로 타이머만이 화면을 민다(아래쪽은 반쯤 보이는 끝 줄이 따라 올라온다).
	mouse_down(hEditor, Surface.Point(598));
	const ULONGLONG nUpStart = ::GetTickCount64();
	while (Surface.Editor.FirstVisibleLine() + 3 > nBottom && ::GetTickCount64() - nUpStart < 5000)
	{
		mouse_move(hEditor, POINT{ 20 + (nMoves++ % 2), -30 });
		pynote::harness::drain_messages();
		::Sleep(5);
	}
	mouse_up(hEditor, POINT{ 20, -30 });
	REQUIRE(Surface.Editor.FirstVisibleLine() + 3 <= nBottom);
	REQUIRE(Surface.Editor.Anchor() == 598);

	Surface.Editor.SetCursorPosition(598);
	const std::size_t nFirst = Surface.Editor.FirstVisibleLine();
	REQUIRE(nFirst > 20);
	click(hEditor, POINT{ 17, 2 });
	REQUIRE(Surface.Editor.CursorPosition() / 2 == nFirst);
	REQUIRE(Surface.Editor.FirstVisibleLine() == nFirst);
}

// 대응 원본 없음. 측정 M10(휠 줄 수·누산·Ctrl/Shift 는 페이지, 스크롤 단위는 시각 행).
TEST_CASE("W5 wheel and scroll bar move visual lines", "[W5-surface]")
{
	C_SURFACE Surface(true, 500, 300);
	const HWND hEditor = Surface.Hwnd();
	std::wstring sLines = L"x";
	for (int nIndex = 1; nIndex < 300; ++nIndex) { sLines += L"\nx"; }
	Surface.Editor.LoadText(sLines, 0);
	REQUIRE(Surface.Editor.Render());
	REQUIRE(Surface.Editor.VisualLineCount() == 300);
	const auto nPage = static_cast<std::size_t>(Surface.Editor.PageLines());
	const std::size_t nMax = 300 - nPage;
	UINT nSetting = 0;
	REQUIRE(::SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &nSetting, 0));
	const std::size_t nNotch = nSetting == WHEEL_PAGESCROLL ? nPage : nSetting;
	const auto Wheel = [hEditor](int _nDelta, WORD _nKeys, unsigned _nModifiers)
		{
			const C_MODIFIERS Held(_nModifiers);
			POINT Centre{ 100, 100 };
			::ClientToScreen(hEditor, &Centre);
			::SendMessageW(hEditor, WM_MOUSEWHEEL,
				MAKEWPARAM(_nKeys, static_cast<WORD>(static_cast<short>(_nDelta))), pack_point(Centre));
		};
	Wheel(-WHEEL_DELTA, 0, 0);
	REQUIRE(Surface.Editor.FirstVisibleLine() == nNotch);
	Wheel(WHEEL_DELTA, 0, 0);
	REQUIRE(Surface.Editor.FirstVisibleLine() == 0);
	for (int nIndex = 0; nIndex < 3; ++nIndex) { Wheel(-WHEEL_DELTA / 3, 0, 0); }
	REQUIRE(Surface.Editor.FirstVisibleLine() == nNotch);
	::SendMessageW(hEditor, WM_VSCROLL, SB_TOP, 0);
	Wheel(-WHEEL_DELTA, MK_CONTROL, KEY_CTRL);
	REQUIRE(Surface.Editor.FirstVisibleLine() == nPage);
	Wheel(-WHEEL_DELTA, MK_SHIFT, KEY_SHIFT);
	REQUIRE(Surface.Editor.FirstVisibleLine() == 2 * nPage);

	::SendMessageW(hEditor, WM_VSCROLL, SB_TOP, 0);
	REQUIRE(Surface.Editor.FirstVisibleLine() == 0);
	::SendMessageW(hEditor, WM_VSCROLL, SB_LINEDOWN, 0);
	REQUIRE(Surface.Editor.FirstVisibleLine() == 1);
	::SendMessageW(hEditor, WM_VSCROLL, SB_PAGEDOWN, 0);
	REQUIRE(Surface.Editor.FirstVisibleLine() == 1 + nPage);
	::SendMessageW(hEditor, WM_VSCROLL, SB_PAGEUP, 0);
	::SendMessageW(hEditor, WM_VSCROLL, SB_LINEUP, 0);
	REQUIRE(Surface.Editor.FirstVisibleLine() == 0);
	::SendMessageW(hEditor, WM_VSCROLL, SB_BOTTOM, 0);
	REQUIRE(Surface.Editor.FirstVisibleLine() == nMax);
	::SendMessageW(hEditor, WM_VSCROLL, SB_LINEDOWN, 0);
	REQUIRE(Surface.Editor.FirstVisibleLine() == nMax);
	SCROLLINFO Info{};
	Info.cbSize = sizeof(Info);
	Info.fMask = SIF_ALL;
	REQUIRE(::GetScrollInfo(hEditor, SB_VERT, &Info));
	REQUIRE(Info.nPage == nPage);
	REQUIRE(Info.nPos == static_cast<int>(nMax));
	REQUIRE(Info.nMax - static_cast<int>(Info.nPage) + 1 == static_cast<int>(nMax));

	// 처리한 키 뒤에는 캐럿이 다시 보인다(최소 스크롤).
	REQUIRE(Surface.Editor.CursorPosition() == 0);
	press(hEditor, VK_RIGHT);
	REQUIRE(Surface.Editor.FirstVisibleLine() == 0);
}

// 대응 원본 없음. 지시서 §3.2 메시지 표(WM_GETTEXT·EM_* 계약).
TEST_CASE("W5 edit control messages follow the win32 contract", "[W5-surface]")
{
	C_SURFACE Surface;
	const HWND hEditor = Surface.Hwnd();
	type_text(hEditor, L"q");
	Surface.Seen.clear();
	REQUIRE(::SendMessageW(hEditor, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L"ab\ncd")) == TRUE);
	REQUIRE(Surface.Seen.empty());
	REQUIRE(can_undo(hEditor) == 0);
	REQUIRE(Surface.Editor.CursorPosition() == 0);
	REQUIRE(::SendMessageW(hEditor, WM_GETTEXTLENGTH, 0, 0) == 5);
	wchar_t Buffer[32]{};
	REQUIRE(::SendMessageW(hEditor, WM_GETTEXT, 32, reinterpret_cast<LPARAM>(Buffer)) == 5);
	REQUIRE(esc(Buffer) == esc(L"ab\ncd"));
	REQUIRE(::SendMessageW(hEditor, WM_GETTEXT, 3, reinterpret_cast<LPARAM>(Buffer)) == 2);
	REQUIRE(esc(Buffer) == "ab");
	Buffer[0] = L'z';
	REQUIRE(::SendMessageW(hEditor, WM_GETTEXT, 1, reinterpret_cast<LPARAM>(Buffer)) == 0);
	REQUIRE(Buffer[0] == L'\0');
	Buffer[0] = L'z';
	REQUIRE(::SendMessageW(hEditor, WM_GETTEXT, 0, reinterpret_cast<LPARAM>(Buffer)) == 0);
	REQUIRE(Buffer[0] == L'z');

	const auto require_selection = [hEditor](WPARAM _nStart, LPARAM _nEnd, DWORD _nFirst, DWORD _nLast)
		{
			CAPTURE(static_cast<long long>(_nStart), static_cast<long long>(_nEnd));
			::SendMessageW(hEditor, EM_SETSEL, _nStart, _nEnd);
			DWORD nStart = 99, nEnd = 99;
			const LRESULT nResult = ::SendMessageW(hEditor, EM_GETSEL,
				reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd));
			REQUIRE(nStart == _nFirst);
			REQUIRE(nEnd == _nLast);
			REQUIRE(static_cast<DWORD>(nResult) == static_cast<DWORD>(MAKELONG(_nFirst, _nLast)));
		};
	require_selection(0, -1, 0, 5);
	require_selection(static_cast<WPARAM>(-1), 0, 5, 5);
	require_selection(2, -1, 2, 5);
	require_selection(10, 100, 5, 5);
	require_selection(3, 1, 1, 3);
	REQUIRE(Surface.Selection() == std::pair<std::size_t, std::size_t>(3, 1));
	REQUIRE(Surface.Seen.empty());

	::SendMessageW(hEditor, EM_SETSEL, 0, 2);
	::SendMessageW(hEditor, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(L"XY"));
	REQUIRE(Surface.Text() == esc(L"XY\ncd"));
	const S_SEEN Replaced = Surface.TakeOne();
	REQUIRE(Replaced.eSource == E_SOURCE::None);
	REQUIRE(can_undo(hEditor) != 0);
	::SendMessageW(hEditor, WM_UNDO, 0, 0);
	REQUIRE(Surface.Text() == esc(L"ab\ncd"));
	::SendMessageW(hEditor, EM_SETSEL, 0, 1);
	::SendMessageW(hEditor, WM_CLEAR, 0, 0);
	REQUIRE(Surface.Text() == esc(L"b\ncd"));

	const LRESULT nCode = ::SendMessageW(hEditor, WM_GETDLGCODE, 0, 0);
	const LRESULT nWanted = DLGC_WANTALLKEYS | DLGC_WANTARROWS | DLGC_WANTCHARS | DLGC_HASSETSEL;
	REQUIRE((nCode & nWanted) == nWanted);
	::SendMessageW(hEditor, WM_SETFONT, reinterpret_cast<WPARAM>(::GetStockObject(DEFAULT_GUI_FONT)), TRUE);
	REQUIRE(::SendMessageW(hEditor, WM_GETFONT, 0, 0) == 0);

	Surface.Editor.LoadText(std::wstring(70000, L'a'), 0);
	::SendMessageW(hEditor, EM_SETSEL, 66000, 70000);
	DWORD nStart = 0, nEnd = 0;
	// 스레드 메시지 훅이 걸려 있으면 user32 가 EM_GETSEL 반환을 32비트로 자른다.
	REQUIRE(static_cast<std::int32_t>(::SendMessageW(hEditor, EM_GETSEL,
		reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd))) == -1);
	REQUIRE(nStart == 66000);
	REQUIRE(nEnd == 70000);
}

// 대응 원본 없음. 지시서 §3.9/J4(Edit + ValuePattern, 호출은 UI 스레드에서 처리).
TEST_CASE("W5 uia exposes an edit with a value pattern served on the ui thread", "[W5-surface]")
{
	const auto pClient = std::make_shared<S_UIA_CLIENT>();
	HRESULT hApartment = E_FAIL;
	HWND hEditorSeen{};
	DWORD nUiThread = 0;
	std::vector<DWORD> NotifyThreads;
	std::vector<E_SOURCE> Sources;
	std::string sAfterSet;
	std::string sAfterUndo;
	std::string sFailure;
	bool bTimedOut = false;
	// UI 스레드를 따로 둔다 - 주 스레드의 COM 아파트 상태에 결과가 좌우되지 않는다.
	std::thread Ui([&]()
		{
			hApartment = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
			nUiThread = ::GetCurrentThreadId();
			try
			{
				TestWindow Host(pynote::harness::TestWindowOptions{ L"W5 uia", 600, 400, true });
				C_TEXT_EDITOR Editor;
				RECT Frame{ 0, 0, 400, 300 };
				if (Editor.Create(Host.hwnd(), Frame, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL,
					WS_EX_CLIENTEDGE, static_cast<UINT>(IDC_DOCUMENT_EDITOR)) != nullptr)
				{
					hEditorSeen = Editor.m_hWnd;
					Editor.LoadText(L"ab\ncd", 0);
					Editor.SetContentChangedHandler([&](const auto& _Change)
						{
							NotifyThreads.push_back(::GetCurrentThreadId());
							Sources.push_back(_Change.eSource);
						});
					::SetFocus(Editor.m_hWnd);
					std::thread Client(&run_uia_client, Editor.m_hWnd, pClient);
					if (pynote::harness::wait_until([&]() { return(pClient->bDone.load()); }, std::chrono::milliseconds(30000)))
					{
						Client.join();
						sAfterSet = esc(Editor.PlainText());
						Editor.Undo();
						sAfterUndo = esc(Editor.PlainText());
					}
					else
					{
						bTimedOut = true;
						Client.detach();
					}
					Editor.SetContentChangedHandler({});
					Editor.DestroyWindow();
				}
				else { sFailure = "editor window was not created"; }
			}
			catch (const std::exception& _Error) { sFailure = _Error.what(); }
			if (SUCCEEDED(hApartment)) { ::CoUninitialize(); }
		});
	Ui.join();
	CAPTURE(sFailure);
	REQUIRE(SUCCEEDED(hApartment));
	REQUIRE(sFailure.empty());
	REQUIRE_FALSE(bTimedOut);
	REQUIRE(SUCCEEDED(pClient->hElement));
	REQUIRE(pClient->nControlType == UIA_EditControlTypeId);
	REQUIRE(esc(pClient->sName) == esc(L"본문 편집기"));
	REQUIRE(pClient->bFocusable != FALSE);
	REQUIRE(pClient->bHasFocus != FALSE);
	REQUIRE(pClient->bEnabled != FALSE);
	REQUIRE(reinterpret_cast<HWND>(pClient->hNative) == hEditorSeen);
	REQUIRE(SUCCEEDED(pClient->hPattern));
	REQUIRE(SUCCEEDED(pClient->hGet));
	REQUIRE(esc(pClient->sValue) == esc(L"ab\ncd"));
	REQUIRE(pClient->bReadOnly == FALSE);
	REQUIRE(SUCCEEDED(pClient->hSet));
	REQUIRE(esc(pClient->sValueAfter) == esc(L"x\ny"));
	REQUIRE(sAfterSet == esc(L"x\ny"));
	REQUIRE(sAfterUndo == esc(L"ab\ncd"));
	// 첫 통지가 SetValue 이고 그 다음이 확인용 Undo 다.
	REQUIRE(Sources.size() == 2);
	REQUIRE(Sources.front() == E_SOURCE::None);
	REQUIRE(NotifyThreads.front() == nUiThread);
}

// 대응 원본 없음. 지시서 §3.6(자리표시자·조합·선택·캐럿 그리기).
TEST_CASE("W5 rendered frame is not blank", "[W5-surface]")
{
	C_SURFACE Surface(true, 500, 300);
	const HWND hEditor = Surface.Hwnd();
	S_PIXELS Pixels;
	Surface.Editor.SetFrameCaptureHook(
		[&Pixels](ID2D1DeviceContext* _pDc) { capture_frame(_pDc, &Pixels); });
	const auto Draw = [&Surface, &Pixels]()
		{
			Pixels = S_PIXELS{};
			REQUIRE(Surface.Editor.Render());
			REQUIRE(Surface.Editor.LastFrame().bPresented);
			REQUIRE(Pixels.bOk);
		};
	Draw();
	REQUIRE(Surface.Editor.LastFrame().bPlaceholderDrawn);
	REQUIRE(Pixels.CountNotBackground() > 0u);
	Surface.Ime.Start(hEditor);
	Surface.Ime.Preedit(hEditor, L"ㅎ");
	Draw();
	REQUIRE(Surface.Editor.LastFrame().bPreeditDrawn);
	REQUIRE(Surface.Editor.LastFrame().bPlaceholderDrawn);
	Surface.Ime.Cancel(hEditor);
	Surface.Ime.End(hEditor);

	Surface.Editor.LoadText(L"first line\n둘째 줄", 0);
	press(hEditor, VK_END);
	Draw();
	REQUIRE_FALSE(Surface.Editor.LastFrame().bPlaceholderDrawn);
	REQUIRE_FALSE(Surface.Editor.LastFrame().bPreeditDrawn);
	REQUIRE(Surface.Editor.LastFrame().bCaretDrawn);
	REQUIRE(Surface.Editor.LastFrame().nDrawnParagraphs == 2);
	REQUIRE(Pixels.CountNotBackground() > 0u);
	Surface.Editor.SelectAll();
	Draw();
	REQUIRE(Pixels.CountNear(::GetSysColor(COLOR_HIGHLIGHT)) > 0u);
	::SetFocus(Surface.Host());
	Draw();
	REQUIRE_FALSE(Surface.Editor.LastFrame().bCaretDrawn);
	Surface.Editor.SetFrameCaptureHook({});
}

// 대응 원본 없음. 지시서 §3.6. 커서와 강조 사각형을 뺀 화소만 세어 글자 자체를 본다.
TEST_CASE("W5 rendered glyphs are visible apart from caret and highlight", "[W5-surface]")
{
	C_SURFACE Surface(true, 500, 300);
	const HWND hEditor = Surface.Hwnd();
	S_PIXELS Pixels;
	Surface.Editor.SetFrameCaptureHook(
		[&Pixels](ID2D1DeviceContext* _pDc) { capture_frame(_pDc, &Pixels); });
	const auto Ink = [&Surface, &Pixels]() -> std::size_t
		{
			Pixels = S_PIXELS{};
			REQUIRE(Surface.Editor.Render());
			REQUIRE(Pixels.bOk);
			return(Pixels.CountNotBackground());
		};
	const auto nCaret = 2 * static_cast<std::size_t>(std::ceil(Surface.Editor.LineHeightDip()
		* static_cast<float>(::GetDpiForWindow(hEditor)) / 96.0f));

	// 조합 글자는 포커스가 있어야 살아 있으므로 커서 화소를 상한으로 뺀다.
	Surface.Editor.LoadText(L" ", 0);
	REQUIRE(Ink() <= nCaret);
	Surface.Ime.Start(hEditor);
	Surface.Ime.Preedit(hEditor, L"한글");
	REQUIRE(Ink() > nCaret + 40);
	Surface.Ime.Cancel(hEditor);
	Surface.Ime.End(hEditor);

	::SetFocus(Surface.Host());
	REQUIRE(Ink() == 0);
	Surface.Editor.LoadText(L"", 0);
	REQUIRE(Ink() > 40);
	Surface.Editor.LoadText(L"first line\n둘째 줄", 0);
	REQUIRE(Ink() > 40);

	// 접힌 한 문단: 첫 줄·가운데 줄·끝 줄 모두 강조 위에 글자가 보인다.
	std::wstring sLong;
	for (int nIndex = 0; nIndex < 60; ++nIndex) { sLong += L"mmmm "; }
	Surface.Editor.LoadText(sLong, 0);
	REQUIRE(Surface.Editor.VisualLineCount() >= 4);
	Surface.Editor.SelectAll();
	REQUIRE(Ink() > 0);
	REQUIRE(Surface.Editor.LastFrame().nHighlightDraws == 3);
	const COLORREF Highlight = ::GetSysColor(COLOR_HIGHLIGHT);
	const LONG nHalf = static_cast<LONG>(nCaret / 4);
	std::vector<LONG> Rows;
	for (std::size_t nAt = 0; nAt + 4 < sLong.size(); nAt += 5)
	{
		const POINT From = Surface.Point(nAt);
		const POINT To = Surface.Point(nAt + 4);
		if (From.y != To.y) { continue; }
		if (Rows.empty() || Rows.back() != From.y) { Rows.push_back(From.y); }
		std::size_t nGlyph = 0;
		std::size_t nBack = 0;
		for (LONG nY = From.y - nHalf + 1; nY < From.y + nHalf - 1; ++nY)
		{
			for (LONG nX = From.x; nX < To.x; ++nX)
			{
				if (Pixels.At(static_cast<UINT>(nX), static_cast<UINT>(nY)) == Highlight) { ++nBack; }
				else { ++nGlyph; }
			}
		}
		CAPTURE(nAt, nGlyph, nBack);
		REQUIRE(nBack > 0);
		REQUIRE(nGlyph > 10);
	}
	REQUIRE(Rows.size() == Surface.Editor.VisualLineCount());
	Surface.Editor.SetFrameCaptureHook({});
}

// 대응 원본 없음. 문단 전체를 다시 그리는 횟수가 줄 수에 비례하면 긴 한 문단의 전체 선택이 화면을 멈춘다.
TEST_CASE("W5 selecting one huge wrapped paragraph redraws it a bounded number of times", "[W5-surface]")
{
	C_SURFACE Surface(true, 500, 300);
	std::wstring sLong;
	while (sLong.size() < 100000) { sLong += L"word "; }
	Surface.Editor.LoadText(sLong, 0);
	Surface.Editor.SelectAll();
	REQUIRE(Surface.Editor.Render());
	REQUIRE(Surface.Editor.LastFrame().nHighlightDraws >= 1);
	REQUIRE(Surface.Editor.LastFrame().nHighlightDraws <= 3);
	::SendMessageW(Surface.Hwnd(), EM_SETSEL, 0, 50000);
	REQUIRE(Surface.Editor.Render());
	REQUIRE(Surface.Editor.LastFrame().nHighlightDraws >= 1);
	REQUIRE(Surface.Editor.LastFrame().nHighlightDraws <= 3);
}

// 대응 원본 없음. 지시서 J3(공유 장치 교체 뒤 옛 장치를 쥔 다른 타깃이 살아 있어도 복구).
TEST_CASE("W5 shared device replacement recovers with another live target", "[W5-surface]")
{
	C_SURFACE Surface(true, 500, 300);
	Surface.Editor.LoadText(L"device text", 0);
	REQUIRE(Surface.Editor.Render());
	REQUIRE(Surface.Editor.LastFrame().bPresented);
	const HWND hOther = ::CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE,
		520, 0, 200, 200, Surface.Host(), nullptr, ::GetModuleHandleW(nullptr), nullptr);
	REQUIRE(hOther != nullptr);
	d2d::C_D2D_SWAP_TARGET Other;
	REQUIRE(Other.Initialize(&Surface.Device(), hOther));
	REQUIRE(Other.IsReady());
	REQUIRE(Surface.Device().HandleDeviceLost());
	Surface.Brushes().OnDeviceLost();
	// 아래 화소 확인이 커서가 아니라 글자를 보게 한다.
	::SetFocus(Surface.Host());
	// 재구축은 다음 paint 에 재시도해도 된다 - 두 번째 그리기는 반드시 화면에 나가야 한다.
	Surface.Editor.Render();
	pynote::harness::drain_messages();
	S_PIXELS Pixels;
	Surface.Editor.SetFrameCaptureHook(
		[&Pixels](ID2D1DeviceContext* _pDc) { capture_frame(_pDc, &Pixels); });
	REQUIRE(Surface.Editor.Render());
	REQUIRE(Surface.Editor.LastFrame().bPresented);
	REQUIRE(Pixels.bOk);
	REQUIRE(Pixels.CountNotBackground() > 0u);
	Surface.Editor.SetFrameCaptureHook({});
	Other.Shutdown();
}
