#include <catch_amalgamated.hpp>

#include <atlbase.h>

#include "CTextEditor.h"
#include "CEditorDropTarget.h"
#include "CCardList.h"
#include "CDocumentPage.h"
#include "Resource.h"
#include "pynote/harness/app_fixture.h"
#include "pynote/harness/win32_harness.h"

#include <commctrl.h>
#include <imm.h>
#include <shlobj_core.h>

// windows.h 의 CreateEvent 매크로가 repositories.h 의 멤버 이름을 바꾸기 전에 걷는다.
#ifdef CreateEvent
#undef CreateEvent
#endif

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/draft_coordinator.h"
#include "pynote/core/application/save_coordinator.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/domain/events.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/storage/migration_runner.h"
#include "pynote/core/storage/repositories.h"

#include <D2DWrapp/D2DBrushCache.h>
#include <D2DWrapp/D2DDevice.h>
#include <D2DWrapp/D2DText.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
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

	constexpr DWORD ALL_EFFECTS = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;

	std::string to_utf8(std::wstring_view _sValue)
	{
		if (_sValue.empty()) { return(std::string{}); }
		const int nRequired = ::WideCharToMultiByte(CP_UTF8, 0, _sValue.data(),
			static_cast<int>(_sValue.size()), nullptr, 0, nullptr, nullptr);
		std::string Result(static_cast<std::size_t>(nRequired), '\0');
		::WideCharToMultiByte(CP_UTF8, 0, _sValue.data(), static_cast<int>(_sValue.size()),
			Result.data(), nRequired, nullptr, nullptr);
		return(Result);
	}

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

	// ---- 데이터 개체: 형식별 바이트를 그대로 돌려준다 ----
	struct S_BLOB
	{
		CLIPFORMAT nFormat{ 0 };
		std::vector<BYTE> Bytes;
	};

	std::vector<BYTE> bytes_of(const void* _pData, std::size_t _nBytes)
	{
		const BYTE* pFirst = static_cast<const BYTE*>(_pData);
		return(std::vector<BYTE>(pFirst, pFirst + _nBytes));
	}

	CLIPFORMAT named_format(const wchar_t* _pName)
	{
		return(static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(_pName)));
	}

	S_BLOB unicode_blob(const std::wstring& _sText)
	{
		return(S_BLOB{ CF_UNICODETEXT, bytes_of(_sText.c_str(), (_sText.size() + 1) * sizeof(wchar_t)) });
	}

	S_BLOB ansi_blob(const std::string& _sText)
	{
		return(S_BLOB{ CF_TEXT, bytes_of(_sText.c_str(), _sText.size() + 1) });
	}

	S_BLOB card_blob()
	{
		static constexpr char PAYLOAD[] = "spoofed-card";
		return(S_BLOB{ named_format(L"application/x-pynote-card-id"), bytes_of(PAYLOAD, sizeof(PAYLOAD) - 1) });
	}

	S_BLOB url_blob(const std::wstring& _sUrl)
	{
		return(S_BLOB{ named_format(L"UniformResourceLocatorW"),
			bytes_of(_sUrl.c_str(), (_sUrl.size() + 1) * sizeof(wchar_t)) });
	}

	S_BLOB uri_list_blob(const std::string& _sList)
	{
		return(S_BLOB{ named_format(L"text/uri-list"), bytes_of(_sList.data(), _sList.size()) });
	}

	S_BLOB hdrop_blob(const std::vector<std::filesystem::path>& _Paths)
	{
		std::wstring sList;
		for (const auto& Path : _Paths)
		{
			sList += Path.wstring();
			sList.push_back(L'\0');
		}
		sList.push_back(L'\0');
		DROPFILES Header{};
		Header.pFiles = sizeof(DROPFILES);
		Header.fWide = TRUE;
		std::vector<BYTE> Bytes = bytes_of(&Header, sizeof(Header));
		const std::vector<BYTE> Names = bytes_of(sList.data(), sList.size() * sizeof(wchar_t));
		Bytes.insert(Bytes.end(), Names.begin(), Names.end());
		return(S_BLOB{ CF_HDROP, std::move(Bytes) });
	}

	class C_DATA final : public IDataObject
	{
	public:
		explicit C_DATA(std::vector<S_BLOB> _Blobs) : m_Blobs(std::move(_Blobs)) {}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID _Riid, void** _ppObject) override
		{
			if (!_ppObject) { return(E_POINTER); }
			*_ppObject = nullptr;
			if (_Riid != IID_IUnknown && _Riid != IID_IDataObject) { return(E_NOINTERFACE); }
			*_ppObject = static_cast<IDataObject*>(this);
			this->AddRef();
			return(S_OK);
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return(++m_nReference); }
		ULONG STDMETHODCALLTYPE Release() override
		{
			const ULONG nLeft = --m_nReference;
			if (nLeft == 0) { delete this; }
			return(nLeft);
		}
		HRESULT STDMETHODCALLTYPE GetData(FORMATETC* _pFormat, STGMEDIUM* _pMedium) override
		{
			if (!_pFormat || !_pMedium) { return(E_POINTER); }
			*_pMedium = STGMEDIUM{};
			const S_BLOB* pBlob = this->find_(_pFormat->cfFormat);
			if (!pBlob) { return(DV_E_FORMATETC); }
			HGLOBAL hMemory = ::GlobalAlloc(GMEM_MOVEABLE, pBlob->Bytes.size());
			if (!hMemory) { return(E_OUTOFMEMORY); }
			void* pTarget = ::GlobalLock(hMemory);
			std::memcpy(pTarget, pBlob->Bytes.data(), pBlob->Bytes.size());
			::GlobalUnlock(hMemory);
			_pMedium->tymed = TYMED_HGLOBAL;
			_pMedium->hGlobal = hMemory;
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return(E_NOTIMPL); }
		HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* _pFormat) override
		{
			if (!_pFormat) { return(E_POINTER); }
			return(this->find_(_pFormat->cfFormat) ? S_OK : DV_E_FORMATETC);
		}
		HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC*) override { return(E_NOTIMPL); }
		HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return(E_NOTIMPL); }
		HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD, IEnumFORMATETC** _ppOut) override
		{
			if (_ppOut) { *_ppOut = nullptr; }
			return(E_NOTIMPL);
		}
		HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override
		{
			return(OLE_E_ADVISENOTSUPPORTED);
		}
		HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return(OLE_E_ADVISENOTSUPPORTED); }
		HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return(OLE_E_ADVISENOTSUPPORTED); }

	private:
		const S_BLOB* find_(CLIPFORMAT _nFormat) const
		{
			for (const S_BLOB& Blob : m_Blobs) { if (Blob.nFormat == _nFormat) { return(&Blob); } }
			return(nullptr);
		}

		std::vector<S_BLOB> m_Blobs;
		ULONG m_nReference{ 1 };
	};

	CComPtr<IDataObject> data_of(std::vector<S_BLOB> _Blobs)
	{
		CComPtr<IDataObject> pData;
		pData.Attach(new C_DATA(std::move(_Blobs)));
		return(pData);
	}

	// ---- 끌기 그림 도우미 대역(스택 객체, 참조 수만 센다) ----
	class C_FAKE_HELPER final : public IDropTargetHelper
	{
	public:
		explicit C_FAKE_HELPER(std::vector<std::string>& _Log) : m_Log(_Log) {}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID _Riid, void** _ppObject) override
		{
			if (!_ppObject) { return(E_POINTER); }
			*_ppObject = nullptr;
			if (_Riid != IID_IUnknown && _Riid != IID_IDropTargetHelper) { return(E_NOINTERFACE); }
			*_ppObject = static_cast<IDropTargetHelper*>(this);
			this->AddRef();
			return(S_OK);
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return(++nReference); }
		ULONG STDMETHODCALLTYPE Release() override { return(--nReference); }
		HRESULT STDMETHODCALLTYPE DragEnter(HWND _hWnd, IDataObject* _pData, POINT* _pPoint,
			DWORD _nEffect) override
		{
			hEntered = _hWnd;
			pEntered = _pData;
			this->log_("enter", _pPoint, _nEffect);
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE DragLeave() override { m_Log.push_back("leave"); return(S_OK); }
		HRESULT STDMETHODCALLTYPE DragOver(POINT* _pPoint, DWORD _nEffect) override
		{
			this->log_("over", _pPoint, _nEffect);
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE Drop(IDataObject* _pData, POINT* _pPoint, DWORD _nEffect) override
		{
			pDropped = _pData;
			this->log_("drop", _pPoint, _nEffect);
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE Show(BOOL) override { return(S_OK); }

		ULONG nReference{ 1 };
		HWND hEntered{};
		IDataObject* pEntered{};
		IDataObject* pDropped{};

	private:
		void log_(const char* _pszName, const POINT* _pPoint, DWORD _nEffect)
		{
			m_Log.push_back(std::string(_pszName) + " " + std::to_string(_pPoint->x) + "," +
				std::to_string(_pPoint->y) + " " + std::to_string(_nEffect));
		}

		std::vector<std::string>& m_Log;
	};

	// ---- 드롭 대상 구동(모달 루프 없음) ----
	POINTL screen_point(HWND _hWnd, POINT _Client)
	{
		::ClientToScreen(_hWnd, &_Client);
		return(POINTL{ _Client.x, _Client.y });
	}

	DWORD drag_enter(IDropTarget* _pTarget, HWND _hWnd, IDataObject* _pData, POINT _Client,
		DWORD _nKeys = MK_LBUTTON, DWORD _nAllowed = ALL_EFFECTS)
	{
		DWORD nEffect = _nAllowed;
		REQUIRE(_pTarget->DragEnter(_pData, _nKeys, screen_point(_hWnd, _Client), &nEffect) == S_OK);
		return(nEffect);
	}

	DWORD drag_over(IDropTarget* _pTarget, HWND _hWnd, POINT _Client,
		DWORD _nKeys = MK_LBUTTON, DWORD _nAllowed = ALL_EFFECTS)
	{
		DWORD nEffect = _nAllowed;
		REQUIRE(_pTarget->DragOver(_nKeys, screen_point(_hWnd, _Client), &nEffect) == S_OK);
		return(nEffect);
	}

	DWORD drop_at(IDropTarget* _pTarget, HWND _hWnd, IDataObject* _pData, POINT _Client,
		DWORD _nKeys = MK_LBUTTON, DWORD _nAllowed = ALL_EFFECTS)
	{
		DWORD nEffect = _nAllowed;
		REQUIRE(_pTarget->Drop(_pData, _nKeys, screen_point(_hWnd, _Client), &nEffect) == S_OK);
		return(nEffect);
	}

	struct S_EFFECTS
	{
		DWORD nEnter{ 0 };
		DWORD nOver{ 0 };
		DWORD nDrop{ 0 };
		bool All(DWORD _nEffect) const { return(nEnter == _nEffect && nOver == _nEffect && nDrop == _nEffect); }
	};

	S_EFFECTS drive(IDropTarget* _pTarget, HWND _hWnd, IDataObject* _pData, POINT _Client,
		DWORD _nKeys = MK_LBUTTON, DWORD _nAllowed = ALL_EFFECTS)
	{
		REQUIRE(_pTarget != nullptr);
		S_EFFECTS Result;
		Result.nEnter = drag_enter(_pTarget, _hWnd, _pData, _Client, _nKeys, _nAllowed);
		Result.nOver = drag_over(_pTarget, _hWnd, _Client, _nKeys, _nAllowed);
		Result.nDrop = drop_at(_pTarget, _hWnd, _pData, _Client, _nKeys, _nAllowed);
		return(Result);
	}

	// ---- 마우스 메시지 ----
	LPARAM pack_point(POINT _Point)
	{
		return(MAKELPARAM(static_cast<WORD>(static_cast<short>(_Point.x)),
			static_cast<WORD>(static_cast<short>(_Point.y))));
	}

	void mouse_down(HWND _hWnd, POINT _Point)
	{
		::SendMessageW(_hWnd, WM_LBUTTONDOWN, MK_LBUTTON, pack_point(_Point));
	}

	void mouse_move(HWND _hWnd, POINT _Point)
	{
		::SendMessageW(_hWnd, WM_MOUSEMOVE, MK_LBUTTON, pack_point(_Point));
	}

	void mouse_up(HWND _hWnd, POINT _Point)
	{
		::SendMessageW(_hWnd, WM_LBUTTONUP, 0, pack_point(_Point));
	}

	// ---- 컨트롤 단독 픽스처(자리 판정에 렌더 서비스가 필요하다) ----
	struct S_SEEN
	{
		E_TEXT_INPUT_SOURCE eSource;
		std::size_t nAdded;
		std::wstring sText;
	};

	class C_SURFACE
	{
	public:
		C_SURFACE() : m_Host(pynote::harness::TestWindowOptions{ L"W5 drop", 900, 700, true })
		{
			REQUIRE(m_Device.Initialize());
			REQUIRE(m_Text.Initialize(&m_Device));
			REQUIRE(m_Brushes.Initialize(&m_Device));
			Editor.AttachRenderServices(&m_Device, &m_Brushes, &m_Text);
			RECT Frame{ 0, 0, 500, 300 };
			REQUIRE(Editor.Create(m_Host.hwnd(), Frame, nullptr,
				WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL, WS_EX_CLIENTEDGE,
				static_cast<UINT>(IDC_DOCUMENT_EDITOR)) != nullptr);
			Editor.SetContentChangedHandler([this](const S_TEXT_CHANGE& _Change)
				{
					Seen.push_back(S_SEEN{ _Change.eSource, _Change.nAddedChars, Editor.PlainText() });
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
		IDropTarget* Target() const { return(Editor.DropTargetForTest()); }
		std::string Text() const { return(esc(Editor.PlainText())); }

		std::pair<std::size_t, std::size_t> Selection() const
		{
			return { Editor.Anchor(), Editor.CursorPosition() };
		}

		void Select(std::size_t _nStart, std::size_t _nEnd)
		{
			::SendMessageW(Editor.m_hWnd, EM_SETSEL, _nStart, static_cast<LPARAM>(_nEnd));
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

		// 선택 안을 누르고 끈다. 끌기 실행기는 이동 메시지 안에서 불린다.
		void DragSelectionFrom(std::size_t _nPosition)
		{
			const POINT Press = this->Point(_nPosition);
			mouse_down(Editor.m_hWnd, Press);
			mouse_move(Editor.m_hWnd, POINT{ Press.x + 40, Press.y + 40 });
			mouse_up(Editor.m_hWnd, POINT{ Press.x + 40, Press.y + 40 });
		}

	private:
		// 선언 순서 = 편집기가 장치 서비스보다 먼저 파괴된다.
		d2d::C_D2D_DEVICE m_Device;
		d2d::C_D2D_TEXT m_Text;
		d2d::C_D2D_BRUSH_CACHE m_Brushes;
		TestWindow m_Host;

	public:
		C_TEXT_EDITOR Editor;
		std::vector<S_SEEN> Seen;
	};

	// ---- IME 각본 ----
	class C_IME
	{
	public:
		C_IME() : m_pComposition(std::make_shared<std::wstring>()) {}

		auto Reader() const
		{
			return([pComposition = m_pComposition](HWND, LPARAM _lParam, auto* _pSnapshot) -> bool
				{
					if ((_lParam & GCS_COMPSTR) != 0) { _pSnapshot->sComposition = *pComposition; }
					if ((_lParam & GCS_CURSORPOS) != 0)
					{
						_pSnapshot->nCompositionCursor = static_cast<int>(pComposition->size());
					}
					return(true);
				});
		}

		void Preedit(HWND _hWnd, std::wstring _sComposition)
		{
			*m_pComposition = std::move(_sComposition);
			::SendMessageW(_hWnd, WM_IME_STARTCOMPOSITION, 0, 0);
			::SendMessageW(_hWnd, WM_IME_COMPOSITION, 0, GCS_COMPSTR | GCS_CURSORPOS);
		}

	private:
		std::shared_ptr<std::wstring> m_pComposition;
	};

	// 목록 조회를 실패시켜 카드 열기만 실패하게 만드는 초안 저장소다.
	class C_FLAKY_STORE final : public app::I_DRAFT_STORE
	{
	public:
		explicit C_FLAKY_STORE(app::I_DRAFT_STORE& _Inner) : m_Inner(_Inner) {}

		bool bFailList{ false };

		storage::E_REPO_RESULT ListDocuments(std::vector<domain::S_DOCUMENT>* _pOut) override
		{
			return(m_Inner.ListDocuments(_pOut));
		}
		storage::E_REPO_RESULT GetDocument(const std::string& _sId, domain::S_DOCUMENT* _pOut) override
		{
			return(m_Inner.GetDocument(_sId, _pOut));
		}
		storage::E_REPO_RESULT ListDrafts(const std::string& _sDocumentId,
			std::vector<domain::S_DRAFT>* _pOut) override
		{
			return(bFailList ? storage::E_REPO_RESULT::Failed : m_Inner.ListDrafts(_sDocumentId, _pOut));
		}
		storage::E_REPO_RESULT GetDraft(const std::string& _sId, domain::S_DRAFT* _pOut) override
		{
			return(m_Inner.GetDraft(_sId, _pOut));
		}
		storage::E_REPO_RESULT GetCard(const std::string& _sId, domain::S_CARD* _pOut) override
		{
			return(m_Inner.GetCard(_sId, _pOut));
		}
		storage::E_REPO_RESULT GetRevision(const std::string& _sId, domain::S_CARD_REVISION* _pOut) override
		{
			return(m_Inner.GetRevision(_sId, _pOut));
		}
		storage::E_REPO_RESULT UpsertDraft(const domain::S_DRAFT& _Draft) override
		{
			return(m_Inner.UpsertDraft(_Draft));
		}
		storage::E_REPO_RESULT DeleteDraft(const std::string& _sId) override { return(m_Inner.DeleteDraft(_sId)); }
		std::string LastError() const override { return(m_Inner.LastError()); }

	private:
		app::I_DRAFT_STORE& m_Inner;
	};

	// ---- 진짜 DB 와 진짜 파일 위의 페이지 픽스처 ----
	class C_PAGE
	{
	public:
		inline static const std::string DocumentA = "document-drop-a";
		inline static const std::string DocumentB = "document-drop-b";
		inline static const std::string WorkspaceId = "window-drop";

		using Errors_t = std::vector<std::pair<std::wstring, std::wstring>>;

		explicit C_PAGE(bool _bServices = false)
			: m_Directory(std::filesystem::temp_directory_path() /
				("NoteEx-W5-drop-" + std::to_string(::GetCurrentProcessId()) + "-" +
				std::to_string(++s_nSequence))),
			  m_Repositories(m_Database), m_RepositoryStore(m_Database, m_Repositories),
			  Store(m_RepositoryStore),
			  m_Parent(pynote::harness::TestWindowOptions{ L"W5 drop page", 960, 480, true })
		{
			std::error_code Error;
			std::filesystem::remove_all(m_Directory, Error);
			REQUIRE(std::filesystem::create_directories(m_Directory));
			const std::filesystem::path Path = m_Directory / "drop.db";
			REQUIRE(m_Database.Open(Path.string()));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, Path.string());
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
			m_Drafts = std::make_unique<app::C_DRAFT_COORDINATOR>(Store, 2000,
				[this]() { return(++m_nClock); }, [this]() { return(++m_nClock); },
				[this]() { return(++m_nClock * 1000); },
				[this]() { ++nDraftIds; if (OnDraftId) { OnDraftId(); } return(this->next_id_("draft")); });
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
			if (_bServices)
			{
				REQUIRE(m_Device.Initialize());
				REQUIRE(m_Text.Initialize(&m_Device));
				REQUIRE(m_Brushes.Initialize(&m_Device));
				m_Page->SetRenderServices(&m_Device, &m_Brushes, &m_Text);
			}
			REQUIRE(m_Page->Init(::GetModuleHandleW(nullptr), m_hLeft, m_hRight,
				m_Database, m_Repositories, *m_CardService, *m_Drafts, *m_Save,
				WorkspaceId, DocumentA,
				[this](HWND)
				{
					++nPrompts;
					if (OnPrompt) { OnPrompt(); }
					return(eChoice);
				}));
			m_Page->Editor().SetImeReader(Ime.Reader());
			m_Page->SetChangeNotifier([this]() { ++nChanges; });
			m_Page->SetDropErrorReporter([this](HWND, const std::wstring& _sTitle, const std::wstring& _sMessage)
				{
					Errors.emplace_back(_sTitle, _sMessage);
				});
			::SetFocus(this->Hwnd());
			pynote::harness::drain_messages();
		}

		~C_PAGE()
		{
			m_Page.reset();
			m_Save.reset();
			m_Drafts.reset();
			m_CardService.reset();
			m_Database.Close();
			std::error_code Error;
			std::filesystem::remove_all(m_Directory, Error);
		}

		C_PAGE(const C_PAGE&) = delete;
		C_PAGE& operator=(const C_PAGE&) = delete;

		C_DOCUMENT_PAGE& Page() { return(*m_Page); }
		C_TEXT_EDITOR& Editor() { return(m_Page->Editor()); }
		HWND Hwnd() const { return(m_Page->EditorHwnd()); }
		IDropTarget* Target() { return(this->Editor().DropTargetForTest()); }
		std::string Text() { return(to_utf8(this->Editor().PlainText())); }
		storage::C_REPOSITORIES& Repositories() { return(m_Repositories); }
		app::C_CARD_SERVICE& CardService() { return(*m_CardService); }
		const std::filesystem::path& Directory() const { return(m_Directory); }

		std::filesystem::path File(const std::wstring& _sName, const std::string& _sBytes) const
		{
			const std::filesystem::path Path = m_Directory / _sName;
			std::ofstream Stream(Path, std::ios::binary);
			Stream.write(_sBytes.data(), static_cast<std::streamsize>(_sBytes.size()));
			Stream.close();
			REQUIRE(Stream.good());
			return(Path);
		}

		std::filesystem::path File(const std::wstring& _sName, const std::wstring& _sText) const
		{
			return(this->File(_sName, to_utf8(_sText)));
		}

		POINT Center() const
		{
			RECT Client{};
			REQUIRE(::GetClientRect(this->Hwnd(), &Client) != FALSE);
			return(POINT{ Client.right / 2, Client.bottom / 2 });
		}

		// 마지막 줄 아래 = 문서 끝이다.
		POINT Below() const
		{
			RECT Client{};
			REQUIRE(::GetClientRect(this->Hwnd(), &Client) != FALSE);
			return(POINT{ 24, Client.bottom - 4 });
		}

		S_EFFECTS Drop(std::vector<S_BLOB> _Blobs, DWORD _nKeys = MK_LBUTTON)
		{
			const CComPtr<IDataObject> pData = data_of(std::move(_Blobs));
			return(drive(this->Target(), this->Hwnd(), pData, this->Center(), _nKeys));
		}

		// 클립보드를 건드리지 않고 타자로 카드를 만든다(첫 글자가 카드를 만들고 나머지는 초안에 남는다).
		void Type(const std::wstring& _sText)
		{
			for (const wchar_t ch : _sText) { ::SendMessageW(this->Hwnd(), WM_CHAR, ch, 1); }
		}

		std::vector<domain::S_CARD> Cards()
		{
			std::vector<domain::S_CARD> Result;
			REQUIRE(m_Repositories.ListCards(DocumentA, &Result) == storage::E_REPO_RESULT::Ok);
			return(Result);
		}

		std::vector<std::string> Bodies()
		{
			std::vector<std::string> Result;
			for (const domain::S_CARD& Card : this->Cards()) { Result.push_back(Card.sBody); }
			return(Result);
		}

		std::optional<std::string> CurrentCardId() const
		{
			const auto* pProjection = m_Page->CardList().Projection();
			REQUIRE(pProjection != nullptr);
			return(pProjection->CurrentCardId());
		}

		bool HasSession() const { return(m_Page->HasSession()); }

		C_FLAKY_STORE& Flaky() { return(Store); }

		// 첫 입력의 카드 생성만 실패시킨다. 파일 가져오기(source = import)는 지난다.
		void DenyTypedCards()
		{
			REQUIRE(m_Database.Execute("CREATE TRIGGER deny_typed BEFORE INSERT ON cards "
				"WHEN NEW.source <> 'import' BEGIN SELECT RAISE(ABORT, 'deny'); END"));
		}
		void AllowTypedCards() { m_Database.Execute("DROP TRIGGER deny_typed"); }

	private:
		std::string next_id_(const char* _pszPrefix)
		{
			return(std::string(_pszPrefix) + "-" + std::to_string(++m_nId));
		}

		std::filesystem::path m_Directory;
		d2d::C_D2D_DEVICE m_Device;
		d2d::C_D2D_TEXT m_Text;
		d2d::C_D2D_BRUSH_CACHE m_Brushes;
		storage::C_DATABASE m_Database;
		storage::C_REPOSITORIES m_Repositories;
		app::C_REPOSITORY_DRAFT_STORE m_RepositoryStore;
		C_FLAKY_STORE Store;
		domain::C_PARAGRAPH_PARSER m_Parser;
		std::unique_ptr<app::C_CARD_SERVICE> m_CardService;
		std::unique_ptr<app::C_DRAFT_COORDINATOR> m_Drafts;
		std::unique_ptr<app::C_SAVE_COORDINATOR> m_Save;
		TestWindow m_Parent;
		HWND m_hLeft{};
		HWND m_hRight{};
		std::unique_ptr<C_DOCUMENT_PAGE> m_Page;
		std::int64_t m_nClock{ 2000 };
		std::uint64_t m_nId{};
		inline static std::atomic<unsigned long> s_nSequence{};

	public:
		C_IME Ime;
		C_DOCUMENT_PAGE::E_LEAVE_CHOICE eChoice{ C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Save };
		int nPrompts{ 0 };
		int nChanges{ 0 };
		int nDraftIds{ 0 };
		Errors_t Errors;
		std::function<void()> OnPrompt;
		// 초안 ID 를 만드는 자리(카드 연결 중)의 장애 주입이다.
		std::function<void()> OnDraftId;
	};

	void require_creation_sources(C_PAGE& _Fixture, const domain::S_CARD& _Card,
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

	// 원본 두 거절 행: 진입·이동·놓기가 모두 거절되고 파일 처리기에 닿지 않는다.
	void require_url_refusal(const std::function<S_BLOB(C_PAGE&)>& _Blob)
	{
		{
			C_PAGE Fixture;
			const S_EFFECTS Effects = Fixture.Drop({ _Blob(Fixture) });
			REQUIRE(Effects.All(DROPEFFECT_NONE));
			REQUIRE(Fixture.Errors.empty());
			REQUIRE(Fixture.nPrompts == 0);
			REQUIRE(Fixture.nChanges == 0);
			REQUIRE(Fixture.Cards().empty());
			REQUIRE(Fixture.Text().empty());
		}
		C_PAGE Fixture;
		std::size_t nDelivered = 0;
		Fixture.Editor().SetFilesDroppedHandler([&nDelivered](const std::vector<std::wstring>&) { ++nDelivered; });
		REQUIRE(Fixture.Drop({ _Blob(Fixture) }).All(DROPEFFECT_NONE));
		REQUIRE(nDelivered == 0);
	}
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_rejected_drag_enter_never_delivers_drop (nonlocal-url)
TEST_CASE("PLAN-W5-0009 nonlocal url drag is never delivered", "[W5-drop]")
{
	require_url_refusal([](C_PAGE&) { return(url_blob(L"https://example.com/note.md")); });
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_rejected_drag_enter_never_delivers_drop (mixed-local-and-nonlocal)
TEST_CASE("PLAN-W5-0010 mixed local and nonlocal urls are refused", "[W5-drop]")
{
	require_url_refusal([](C_PAGE& _Fixture)
		{
			const std::filesystem::path Local = _Fixture.File(L"local.txt", std::wstring(L"로컬"));
			std::wstring sLocal = Local.generic_wstring();
			return(uri_list_blob("file:///" + to_utf8(sLocal) + "\r\nhttps://example.com/note.md\r\n"));
		});
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_single_file_drop_connects_and_starts_cursor_at_zero
TEST_CASE("PLAN-W5-0011 single file drop connects with cursor zero", "[W5-drop][WTL-CAP-TI-017]")
{
	C_PAGE Fixture;
	const auto Path = Fixture.File(L"single.md", std::wstring(L"첫 줄\n둘째 줄"));
	REQUIRE_FALSE(Fixture.HasSession());
	std::vector<std::string> Revealed;
	Fixture.Page().SetRevealObserver([&Revealed](const std::string& _sCardId) { Revealed.push_back(_sCardId); });

	REQUIRE(Fixture.Drop({ hdrop_blob({ Path }) }).All(DROPEFFECT_COPY));

	const auto Cards = Fixture.Cards();
	REQUIRE(Cards.size() == 1);
	REQUIRE(Fixture.HasSession());
	REQUIRE_FALSE(Fixture.Page().HasDirtySession());
	REQUIRE(Fixture.CurrentCardId() == Cards.front().sId);
	REQUIRE(Fixture.Text() == to_utf8(L"첫 줄\n둘째 줄"));
	REQUIRE(Fixture.Editor().CursorPosition() == 0);
	REQUIRE(::GetFocus() == Fixture.Hwnd());
	REQUIRE(Fixture.nChanges == 1);
	// 연결은 한 번이다 - 노출은 열기 전 1회와 연결 1회뿐이고(원본 open_card·card_connected) 초안도 하나다.
	REQUIRE(Revealed == std::vector<std::string>{ Cards.front().sId, Cards.front().sId });
	REQUIRE(Fixture.nDraftIds == 1);
	REQUIRE(Fixture.nPrompts == 0);
	REQUIRE(Fixture.Errors.empty());
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_card_mime_drop_is_ignored_by_editor
TEST_CASE("PLAN-W5-0012 card mime drag is refused by the editor", "[W5-drop][WTL-CAP-FI-098][WTL-CAP-TI-016]")
{
	C_PAGE Fixture;
	REQUIRE(Fixture.Drop({ card_blob() }).All(DROPEFFECT_NONE));
	// 글이 함께 실려도 카드 형식이면 거절이다.
	REQUIRE(Fixture.Drop({ card_blob(), unicode_blob(L"카드 본문") }).All(DROPEFFECT_NONE));
	REQUIRE(Fixture.Text().empty());
	REQUIRE(Fixture.Cards().empty());
	REQUIRE(Fixture.Errors.empty());

	std::size_t nDelivered = 0;
	Fixture.Editor().SetFilesDroppedHandler([&nDelivered](const std::vector<std::wstring>&) { ++nDelivered; });
	REQUIRE(Fixture.Drop({ card_blob() }).All(DROPEFFECT_NONE));
	REQUIRE(nDelivered == 0);
}

// 대응 원본 없음. 카드 목록이 실제로 싣는 데이터 개체(글 형식 포함)도 편집기가 거절하는지 본다.
TEST_CASE("W5 card list drag payload is refused by the editor", "[W5-drop][WTL-CAP-TI-016]")
{
	C_PAGE Fixture;
	Fixture.Type(L"끌 카드");
	REQUIRE(Fixture.Cards().size() == 1);
	CComPtr<IDataObject> pData;
	pData.Attach(Fixture.Page().CardList().CreateDragDataObject(Fixture.Cards().front().sId));
	REQUIRE(pData != nullptr);
	REQUIRE(drive(Fixture.Target(), Fixture.Hwnd(), pData, Fixture.Below()).All(DROPEFFECT_NONE));
	REQUIRE(Fixture.Text() == to_utf8(L"끌 카드"));
	REQUIRE(Fixture.Cards().size() == 1);
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_url_with_companion_text_does_not_insert_text
TEST_CASE("PLAN-W5-0013 companion text of file urls is not inserted", "[W5-drop][WTL-CAP-TI-017]")
{
	C_PAGE Fixture;
	const std::wstring sCompanion = L"삽입되면 안 되는 경로 문자열";
	const auto First = Fixture.File(L"one.md", std::wstring(L"파일 하나"));
	const auto Second = Fixture.File(L"two.txt", std::wstring(L"파일 둘"));

	REQUIRE(Fixture.Drop({ hdrop_blob({ First, Second }), unicode_blob(sCompanion) }).All(DROPEFFECT_COPY));

	REQUIRE(Fixture.Text().empty());
	REQUIRE(Fixture.Bodies() == std::vector<std::string>{ to_utf8(L"파일 하나"), to_utf8(L"파일 둘") });
	for (const std::string& sBody : Fixture.Bodies())
	{
		REQUIRE(sBody.find(to_utf8(sCompanion)) == std::string::npos);
	}
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_plain_text_drop_still_creates_typing_paste_card
TEST_CASE("PLAN-W5-0014 plain text drop creates a paste card", "[W5-drop][WTL-CAP-FI-098][WTL-CAP-TI-017]")
{
	C_PAGE Fixture;
	REQUIRE(Fixture.Drop({ unicode_blob(L"순수 텍스트 드롭") }).All(DROPEFFECT_COPY));

	const auto Cards = Fixture.Cards();
	REQUIRE(Cards.size() == 1);
	REQUIRE(Cards.front().sBody == to_utf8(L"순수 텍스트 드롭"));
	require_creation_sources(Fixture, Cards.front(), domain::E_CARD_SOURCE::Paste,
		domain::E_CAPTURE_OPERATION_SOURCE::Paste, domain::E_EVENT_SOURCE::Paste);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_text_mime_drop_uses_paste_source
TEST_CASE("PLAN-W5-0027 text mime drop uses paste source", "[W5-drop][WTL-CAP-FI-098]")
{
	C_PAGE Fixture;
	REQUIRE(Fixture.Drop({ unicode_blob(L"드롭 본문") }).All(DROPEFFECT_COPY));

	const auto Cards = Fixture.Cards();
	REQUIRE(Cards.size() == 1);
	REQUIRE(Cards.front().eSource == domain::E_CARD_SOURCE::Paste);
	REQUIRE(Cards.front().sBody == to_utf8(L"드롭 본문"));
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_drop_on_empty_surface_with_text_preserves_widget_text (본문·카드 절반 - 카드 없는 NEW 초안은 네이티브에 없다)
TEST_CASE("PLAN-W5-0015 file drop on the unconnected surface keeps the typed text", "[W5-drop][PLAN-W5-0015]")
{
	C_PAGE Fixture;
	for (int i = 0; i < 3; ++i) { ::SendMessageW(Fixture.Hwnd(), WM_CHAR, L' ', 1); }
	REQUIRE_FALSE(Fixture.HasSession());
	REQUIRE(Fixture.Text() == "   ");
	const auto First = Fixture.File(L"one.txt", std::wstring(L"첫 파일"));
	const auto Second = Fixture.File(L"two.md", std::wstring(L"둘째 파일"));

	REQUIRE(Fixture.Drop({ hdrop_blob({ First, Second }) }).All(DROPEFFECT_COPY));

	REQUIRE_FALSE(Fixture.HasSession());
	REQUIRE(Fixture.Text() == "   ");
	REQUIRE(Fixture.Bodies() == std::vector<std::string>{ to_utf8(L"첫 파일"), to_utf8(L"둘째 파일") });
}

namespace
{
	// 원본 두 매개변수 행의 공통 몸통: 저장된 카드가 연결된 채 파일 하나를 놓고 새 카드 연결만 깨뜨린다.
	void check_failed_connection(const std::function<void(C_PAGE&)>& _Break)
	{
		C_PAGE Fixture;
		Fixture.Type(L"clean card");
		REQUIRE(Fixture.Page().Save());
		const auto Before = Fixture.Cards();
		REQUIRE(Before.size() == 1);
		const auto Path = Fixture.File(L"broken.txt", std::wstring(L"연결 실패 카드"));
		_Break(Fixture);

		REQUIRE(Fixture.Drop({ hdrop_blob({ Path }) }).All(DROPEFFECT_COPY));

		const auto Cards = Fixture.Cards();
		REQUIRE(Cards.size() == 2);
		CHECK(Cards.back().eSource == domain::E_CARD_SOURCE::Import);
		CHECK(Cards.back().sBody == to_utf8(L"연결 실패 카드"));
		CHECK(Cards.front().sBody == Before.front().sBody);
		CHECK_FALSE(Fixture.HasSession());
		CHECK(Fixture.Text().empty());
		CHECK(Fixture.Errors == C_PAGE::Errors_t{ { L"파일 드롭 실패",
			L"생성/연결 실패:\n- 생성한 카드를 편집면에 연결하지 못했습니다." } });
	}
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_single_import_draft_coordinator_return_and_exception_failures[return]
TEST_CASE("PLAN-W6-0034 a refused draft open leaves an empty editor and reports once", "[W5-drop][PLAN-W6-0034]")
{
	check_failed_connection([](C_PAGE& _Fixture) { _Fixture.Flaky().bFailList = true; });
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_single_import_draft_coordinator_return_and_exception_failures[exception]
TEST_CASE("PLAN-W6-0035 a throwing draft open leaves an empty editor and reports once", "[W5-drop][PLAN-W6-0035]")
{
	check_failed_connection([](C_PAGE& _Fixture)
		{
			_Fixture.OnDraftId = []() { throw std::runtime_error("injected draft open"); };
		});
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_single_success_among_multiple_files_still_connects_editor
TEST_CASE("PLAN-W5-0016 blank file is reported and the only card connects", "[W5-drop]")
{
	C_PAGE Fixture;
	const auto Blank = Fixture.File(L"blank.txt", std::string(" \r\n\t"));
	const auto Good = Fixture.File(L"good.txt", std::wstring(L"살아남은 카드"));

	REQUIRE(Fixture.Drop({ hdrop_blob({ Blank, Good }) }).All(DROPEFFECT_COPY));

	const auto Cards = Fixture.Cards();
	REQUIRE(Cards.size() == 1);
	REQUIRE(Cards.front().sBody == to_utf8(L"살아남은 카드"));
	REQUIRE(Fixture.HasSession());
	REQUIRE(Fixture.Text() == Cards.front().sBody);
	REQUIRE(Fixture.CurrentCardId() == Cards.front().sId);
	REQUIRE(Fixture.Errors == C_PAGE::Errors_t{ { L"파일 드롭 실패",
		L"판독 실패:\n- blank.txt: 가져올 비어 있지 않은 문단이 없습니다." } });
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_internal_text_move_creates_once_from_drop_insert_phase
TEST_CASE("PLAN-W5-0057 internal text move creates one card from the insert phase", "[W5-drop]")
{
	C_PAGE Fixture;
	const HWND hEditor = Fixture.Hwnd();
	Fixture.Editor().LoadText(L"ABC", 0);
	::SendMessageW(hEditor, EM_SETSEL, 0, 1);
	::SendMessageW(hEditor, WM_CLEAR, 0, 0);
	REQUIRE(Fixture.Text() == "BC");
	REQUIRE(Fixture.Cards().empty());

	const CComPtr<IDataObject> pData = data_of({ unicode_blob(L"A") });
	REQUIRE(drive(Fixture.Target(), hEditor, pData, Fixture.Below(), MK_LBUTTON | MK_SHIFT)
		.All(DROPEFFECT_MOVE));

	const auto Cards = Fixture.Cards();
	REQUIRE(Cards.size() == 1);
	REQUIRE(Fixture.Text() == "BCA");
	REQUIRE(Cards.front().sBody == Fixture.Text());
	require_creation_sources(Fixture, Cards.front(), domain::E_CARD_SOURCE::Paste,
		domain::E_CAPTURE_OPERATION_SOURCE::Paste, domain::E_EVENT_SOURCE::Paste);
}

// 대응 원본: tests/ui/test_single_editor_surface.py::test_file_url_with_companion_text_imports_file_without_inserting_path
TEST_CASE("PLAN-W5-0058 file url with companion text imports the file", "[W5-drop][WTL-CAP-TI-017]")
{
	C_PAGE Fixture;
	const auto Path = Fixture.File(L"note.pdf", std::wstring(L"확장자와 무관한 파일 본문"));

	const S_EFFECTS Effects = Fixture.Drop({ hdrop_blob({ Path }), unicode_blob(Path.wstring()) });

	REQUIRE(Effects.nEnter == DROPEFFECT_COPY);
	REQUIRE(Effects.nDrop == DROPEFFECT_COPY);
	const auto Cards = Fixture.Cards();
	REQUIRE(Cards.size() == 1);
	REQUIRE(Cards.front().sBody == to_utf8(L"확장자와 무관한 파일 본문"));
	REQUIRE(Cards.front().sBody.find(to_utf8(Path.wstring())) == std::string::npos);
	REQUIRE(Fixture.Text() == Cards.front().sBody);
	REQUIRE(Fixture.HasSession());
	REQUIRE(Fixture.CurrentCardId() == Cards.front().sId);
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_multi_card_drop_reveals_last_created_card_without_connecting
TEST_CASE("PLAN-W7-0028 multi card drop reveals the last card without connecting", "[W5-drop]")
{
	C_PAGE Fixture;
	const auto First = Fixture.File(L"first.txt", std::wstring(L"첫 카드"));
	const auto Last = Fixture.File(L"last.txt", std::wstring(L"마지막 카드"));
	REQUIRE(::GetFocus() == Fixture.Hwnd());
	std::vector<std::string> Revealed;
	Fixture.Page().SetRevealObserver([&Revealed](const std::string& _sCardId) { Revealed.push_back(_sCardId); });

	REQUIRE(Fixture.Drop({ hdrop_blob({ First, Last }) }).All(DROPEFFECT_COPY));

	const auto Cards = Fixture.Cards();
	REQUIRE(Fixture.Bodies() == std::vector<std::string>{ to_utf8(L"첫 카드"), to_utf8(L"마지막 카드") });
	const std::string sTarget = Cards.back().sId;
	REQUIRE(Revealed == std::vector<std::string>{ sTarget });
	REQUIRE(Fixture.CurrentCardId() == sTarget);
	REQUIRE(Fixture.Page().CardList().Projection()->SelectedCardIds() == std::vector<std::string>{ sTarget });
	REQUIRE_FALSE(Fixture.HasSession());
	REQUIRE(Fixture.Text().empty());
	REQUIRE(::GetFocus() == Fixture.Hwnd());
	REQUIRE(Fixture.nChanges == 1);
	REQUIRE(Fixture.Errors.empty());
}

// 대응 원본: tests/ui/test_editor_file_drop.py::test_multi_card_drop_scrolls_offscreen_last_created_card_into_view
TEST_CASE("PLAN-W7-0029 multi card drop scrolls the last card into view", "[W5-drop]")
{
	C_PAGE Fixture;
	for (int i = 0; i < 20; ++i)
	{
		domain::S_CARD Card;
		REQUIRE(Fixture.CardService().CreateCard(C_PAGE::DocumentA, to_utf8(L"기존 카드 ") + std::to_string(i),
			domain::E_CAPTURE_OPERATION_SOURCE::Typing, std::nullopt, &Card) == app::E_CARD_SERVICE_RESULT::Ok);
	}
	REQUIRE(Fixture.Page().Refresh());
	Fixture.Page().SetSortMode(domain::E_CARD_LIST_SORT_MODE::Capture);
	C_CARD_LIST& List = Fixture.Page().CardList();
	List.ScrollToPixel(0);
	REQUIRE(List.RowCount() == 20);
	REQUIRE(List.RowRectDip(19).nTop >= List.ViewportHeightDip());
	const auto First = Fixture.File(L"visible-first.txt", std::wstring(L"새 첫 카드"));
	const auto Last = Fixture.File(L"visible-last.txt", std::wstring(L"새 마지막 카드"));
	// 원본은 명시 노출이 한 번이고 그때 대상 행은 화면 밖이다.
	std::vector<std::string> Revealed;
	bool bOffscreen = false;
	Fixture.Page().SetRevealObserver([&](const std::string& _sCardId)
		{
			Revealed.push_back(_sCardId);
			const auto nTargetRow = List.Projection()->RowForCard(_sCardId);
			bOffscreen = nTargetRow && List.RowRectDip(*nTargetRow).nTop >= List.ViewportHeightDip();
		});

	REQUIRE(Fixture.Drop({ hdrop_blob({ First, Last }) }).All(DROPEFFECT_COPY));

	const auto Cards = Fixture.Cards();
	REQUIRE(Cards.size() == 22);
	std::vector<std::string> Imported;
	std::string sTarget;
	for (const domain::S_CARD& Card : Cards)
	{
		if (Card.eSource != domain::E_CARD_SOURCE::Import) { continue; }
		Imported.push_back(Card.sBody);
		sTarget = Card.sId;
	}
	REQUIRE(Imported == std::vector<std::string>{ to_utf8(L"새 첫 카드"), to_utf8(L"새 마지막 카드") });
	REQUIRE(Revealed == std::vector<std::string>{ sTarget });
	REQUIRE(bOffscreen);
	const auto nRow = List.Projection()->RowForCard(sTarget);
	REQUIRE(nRow.has_value());
	const auto Rect = List.RowRectDip(*nRow);
	REQUIRE(Rect.nTop < List.ViewportHeightDip());
	REQUIRE(Rect.Bottom() > 0);
	REQUIRE(List.ScrollOffsetDip() > 0);
	REQUIRE(Fixture.CurrentCardId() == sTarget);
	REQUIRE_FALSE(Fixture.HasSession());
	REQUIRE(Fixture.Errors.empty());
}

// 대응 원본 없음. 원본 _handle_files_dropped 의 이탈 거절 갈래(판독 오류만 알리고 편집 본문을 둔다).
TEST_CASE("W5 refused leave creates nothing and keeps the editor text", "[W5-drop]")
{
	C_PAGE Fixture;
	Fixture.Type(L"연결된 카드!");
	REQUIRE(Fixture.Page().HasDirtySession());
	Fixture.eChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Cancel;
	const auto Blank = Fixture.File(L"blank.txt", std::string(" "));
	const auto Good = Fixture.File(L"good.txt", std::wstring(L"들어오면 안 되는 카드"));
	// 원본 can_leave_editor(protect_now=True): 묻기 전에 최신 초안이 보호돼 있다.
	std::vector<std::string> ProtectedAtPrompt;
	Fixture.OnPrompt = [&]()
		{
			std::vector<domain::S_DRAFT> Drafts;
			REQUIRE(Fixture.Repositories().ListDrafts(C_PAGE::DocumentA, &Drafts) == storage::E_REPO_RESULT::Ok);
			for (const domain::S_DRAFT& Draft : Drafts) { ProtectedAtPrompt.push_back(Draft.sDraftText); }
		};

	REQUIRE(Fixture.Drop({ hdrop_blob({ Blank, Good }) }).All(DROPEFFECT_COPY));

	REQUIRE(Fixture.nPrompts == 1);
	REQUIRE(ProtectedAtPrompt == std::vector<std::string>{ to_utf8(L"연결된 카드!") });
	REQUIRE(Fixture.Cards().size() == 1);
	REQUIRE(Fixture.Text() == to_utf8(L"연결된 카드!"));
	REQUIRE(Fixture.Page().HasDirtySession());
	REQUIRE(Fixture.Errors == C_PAGE::Errors_t{ { L"파일 드롭 실패",
		L"판독 실패:\n- blank.txt: 가져올 비어 있지 않은 문단이 없습니다." } });
}

// 대응 원본 없음. 원본 can_leave_editor 는 조합 중이면 묻지 않고 거절한다.
TEST_CASE("W5 composing editor refuses a file drop without prompting", "[W5-drop]")
{
	C_PAGE Fixture;
	Fixture.Type(L"조합 중 카드");
	Fixture.Ime.Preedit(Fixture.Hwnd(), L"ㅎ");
	REQUIRE(Fixture.Editor().IsComposing());
	const auto Good = Fixture.File(L"good.txt", std::wstring(L"들어오면 안 되는 카드"));

	Fixture.Drop({ hdrop_blob({ Good }) });

	REQUIRE(Fixture.nPrompts == 0);
	REQUIRE(Fixture.Cards().size() == 1);
	REQUIRE(Fixture.Errors.empty());
}

// 대응 원본 없음. 카드도 세션도 없는 편집면의 조합도 거절이다(원본 _protect_empty_surface).
TEST_CASE("W5 composing editor without a session refuses a file drop", "[W5-drop]")
{
	const bool bTwo = GENERATE(false, true);
	const bool bText = GENERATE(false, true);
	CAPTURE(bTwo, bText);
	C_PAGE Fixture;
	if (bText) { Fixture.Editor().LoadText(L"안녕", 2); }
	Fixture.Ime.Preedit(Fixture.Hwnd(), L"하");
	REQUIRE(Fixture.Editor().IsComposing());
	REQUIRE_FALSE(Fixture.HasSession());
	std::vector<std::filesystem::path> Paths{ Fixture.File(L"one.txt", std::wstring(L"one")) };
	if (bTwo) { Paths.push_back(Fixture.File(L"two.txt", std::wstring(L"two"))); }

	Fixture.Drop({ hdrop_blob(Paths) });

	REQUIRE(Fixture.nPrompts == 0);
	REQUIRE(Fixture.Cards().empty());
	REQUIRE(Fixture.Editor().IsComposing());
	REQUIRE(Fixture.Text() == to_utf8(bText ? L"안녕" : L""));
	REQUIRE(Fixture.Errors.empty());
}

// 카드 생성 실패로 편집면에만 남은 본문은 이탈 게이트가 묻는다. 원본은 연결 전 초안에 두고 묻지 않는다.
TEST_CASE("W5 card-less text is not erased by a file drop", "[W5-drop]")
{
	C_PAGE Fixture;
	Fixture.DenyTypedCards();
	Fixture.Type(L"unsaved words");
	REQUIRE_FALSE(Fixture.HasSession());
	REQUIRE(Fixture.Cards().empty());
	const auto Good = Fixture.File(L"one.txt", std::wstring(L"one"));
	::SetFocus(Fixture.Page().CardListHwnd());

	SECTION("cancel and failed save keep the text")
	{
		Fixture.eChoice = GENERATE(C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Cancel, C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Save);
		Fixture.Drop({ hdrop_blob({ Good }) });
		REQUIRE(Fixture.nPrompts == 1);
		REQUIRE(Fixture.Cards().empty());
		REQUIRE_FALSE(Fixture.HasSession());
		REQUIRE(Fixture.Text() == "unsaved words");
		REQUIRE(::GetFocus() == Fixture.Hwnd());
	}
	SECTION("discard")
	{
		Fixture.eChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Discard;
		Fixture.Drop({ hdrop_blob({ Good }) });
		REQUIRE(Fixture.nPrompts == 1);
		REQUIRE(Fixture.Bodies() == std::vector<std::string>{ "one" });
		REQUIRE(Fixture.Text() == "one");
		REQUIRE(Fixture.HasSession());
	}
	SECTION("save retries the card")
	{
		Fixture.OnPrompt = [&Fixture]() { Fixture.AllowTypedCards(); };
		Fixture.Drop({ hdrop_blob({ Good }) });
		REQUIRE(Fixture.nPrompts == 1);
		REQUIRE(Fixture.Bodies() == std::vector<std::string>{ "unsaved words", "one" });
		REQUIRE(Fixture.Text() == "one");
		REQUIRE(Fixture.HasSession());
	}
}

TEST_CASE("W5 card-less text is not erased by opening another card", "[W5-drop]")
{
	C_PAGE Fixture;
	domain::S_CARD Target;
	REQUIRE(Fixture.CardService().CreateCard(C_PAGE::DocumentA, "target",
		domain::E_CAPTURE_OPERATION_SOURCE::Typing, std::nullopt, &Target) == app::E_CARD_SERVICE_RESULT::Ok);
	REQUIRE(Fixture.Page().Refresh());
	Fixture.DenyTypedCards();
	Fixture.Type(L"unsaved words");
	REQUIRE_FALSE(Fixture.HasSession());
	::SetFocus(Fixture.Page().CardListHwnd());

	SECTION("cancel and failed save keep the text")
	{
		Fixture.eChoice = GENERATE(C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Cancel, C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Save);
		REQUIRE_FALSE(Fixture.Page().OpenCard(Target.sId));
		REQUIRE(Fixture.nPrompts == 1);
		REQUIRE(Fixture.Cards().size() == 1);
		REQUIRE_FALSE(Fixture.HasSession());
		REQUIRE(Fixture.Text() == "unsaved words");
		REQUIRE(::GetFocus() == Fixture.Hwnd());
	}
	SECTION("discard")
	{
		Fixture.eChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Discard;
		REQUIRE(Fixture.Page().OpenCard(Target.sId));
		REQUIRE(Fixture.nPrompts == 1);
		REQUIRE(Fixture.Bodies() == std::vector<std::string>{ "target" });
		REQUIRE(Fixture.Text() == "target");
		REQUIRE(Fixture.HasSession());
	}
	SECTION("save retries the card")
	{
		Fixture.OnPrompt = [&Fixture]() { Fixture.AllowTypedCards(); };
		REQUIRE(Fixture.Page().OpenCard(Target.sId));
		REQUIRE(Fixture.nPrompts == 1);
		REQUIRE(Fixture.Bodies() == std::vector<std::string>{ "target", "unsaved words" });
		REQUIRE(Fixture.Text() == "target");
		REQUIRE(Fixture.CurrentCardId() == Target.sId);
	}
}

TEST_CASE("W5 blank card-less text does not ask before a file drop", "[W5-drop]")
{
	C_PAGE Fixture;
	Fixture.Editor().LoadText(L" \r\n ", 0);
	const auto Good = Fixture.File(L"one.txt", std::wstring(L"one"));

	Fixture.Drop({ hdrop_blob({ Good }) });

	REQUIRE(Fixture.nPrompts == 0);
	REQUIRE(Fixture.Bodies() == std::vector<std::string>{ "one" });
}

// 카드는 만들어졌으나 연결에 실패한 뒤의 타자는 카드에 없다 - 저장 선택이 그 본문까지 써야 한다.
TEST_CASE("W5 save at the leave gate writes text typed after a failed connection", "[W5-drop]")
{
	C_PAGE Fixture;
	Fixture.Flaky().bFailList = true;
	Fixture.Type(L"kept words");
	REQUIRE_FALSE(Fixture.HasSession());
	REQUIRE(Fixture.Cards().size() == 1);
	Fixture.OnPrompt = [&Fixture]() { Fixture.Flaky().bFailList = false; };
	const auto Good = Fixture.File(L"one.txt", std::wstring(L"one"));

	Fixture.Drop({ hdrop_blob({ Good }) });

	REQUIRE(Fixture.nPrompts == 1);
	REQUIRE(Fixture.Bodies() == std::vector<std::string>{ "kept words", "one" });
}

// 셸의 질문은 먼저 저장을 시도하고 실패했을 때만 묻는다(CMain.cpp open_page_).
TEST_CASE("W5 closing a window with card-less text saves it or asks", "[W5-drop]")
{
	using pynote::harness::C_APP_FIXTURE;
	C_APP_FIXTURE Fixture;
	Fixture.CreateDocument("second", 1);
	const std::string sDocument = Fixture.CreateDocument("first", 2);
	Fixture.Start();
	REQUIRE(Fixture.App().CreateMainWindow());
	REQUIRE(Fixture.WindowCount() == 2);
	C_MAIN& Window = Fixture.Window(0);
	REQUIRE(*Window.DocumentId() == sDocument);
	Fixture.Execute("CREATE TRIGGER deny_card BEFORE INSERT ON cards BEGIN SELECT RAISE(ABORT, 'deny'); END");
	C_APP_FIXTURE::Type(Window, L"unsaved words");
	REQUIRE_FALSE(Window.DocumentPage().HasSession());
	const auto cards = [&]()
	{
		std::vector<domain::S_CARD> Cards;
		REQUIRE(Fixture.App().Repositories().ListCards(sDocument, &Cards) == storage::E_REPO_RESULT::Ok);
		return(Cards);
	};
	REQUIRE(cards().empty());

	SECTION("cancel keeps the window and the text")
	{
		Fixture.App().RequestCloseWindow(Window.Token());
		Fixture.Pump();
		REQUIRE(Fixture.nLeaveAsks == 1);
		REQUIRE(Fixture.WindowCount() == 2);
		REQUIRE(::GetWindowTextLengthW(Window.DocumentPage().EditorHwnd()) == 13);
		Fixture.LeaveChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Discard;
	}
	SECTION("discard closes the window")
	{
		Fixture.LeaveChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Discard;
		Fixture.App().RequestCloseWindow(Window.Token());
		Fixture.Pump();
		REQUIRE(Fixture.nLeaveAsks == 1);
		REQUIRE(Fixture.WindowCount() == 1);
		REQUIRE(cards().empty());
	}
	SECTION("a card that can be created again is saved without asking")
	{
		Fixture.Execute("DROP TRIGGER deny_card");
		Fixture.App().RequestCloseWindow(Window.Token());
		Fixture.Pump();
		REQUIRE(Fixture.nLeaveAsks == 0);
		REQUIRE(Fixture.WindowCount() == 1);
		REQUIRE(cards().size() == 1);
		REQUIRE(cards().front().sBody == "unsaved words");
	}
}

// 대응 원본 없음. 만든 카드를 열지 못하면 원본 문구로 알린다(document_page.py:725~726).
TEST_CASE("W5 unopened imported card is reported", "[W5-drop]")
{
	C_PAGE Fixture;
	Fixture.Flaky().bFailList = true;
	const auto Good = Fixture.File(L"good.txt", std::wstring(L"만들어지는 카드"));

	REQUIRE(Fixture.Drop({ hdrop_blob({ Good }) }).All(DROPEFFECT_COPY));

	REQUIRE(Fixture.Cards().size() == 1);
	REQUIRE_FALSE(Fixture.HasSession());
	// 원본 open_card 는 열기 전에 행을 먼저 드러낸다.
	REQUIRE(Fixture.CurrentCardId() == Fixture.Cards().front().sId);
	REQUIRE(Fixture.Errors == C_PAGE::Errors_t{ { L"파일 드롭 실패",
		L"생성/연결 실패:\n- 생성한 카드를 편집면에 연결하지 못했습니다." } });
}

// 대응 원본 없음. 원본 open_card 는 이력 화면에서도 카드 화면으로 돌아와 연다.
TEST_CASE("W5 single file drop returns from the history screen", "[W5-drop]")
{
	C_PAGE Fixture;
	Fixture.Page().ShowHistory();
	REQUIRE(Fixture.Page().IsHistoryVisible());
	const auto Good = Fixture.File(L"good.txt", std::wstring(L"연결할 카드"));

	REQUIRE(Fixture.Drop({ hdrop_blob({ Good }) }).All(DROPEFFECT_COPY));

	REQUIRE_FALSE(Fixture.Page().IsHistoryVisible());
	REQUIRE(Fixture.HasSession());
	REQUIRE(Fixture.Editor().CursorPosition() == 0);
}

// 대응 원본 없음. 제품처럼 OleInitialize 한 스레드에서는 창이 대상을 등록하고 파괴 때 거둔다.
TEST_CASE("W5 editor registers its drop target on an OLE thread", "[W5-drop]")
{
	HRESULT hrOle = E_FAIL;
	bool bRegistered = false;
	bool bAfterDestroy = true;
	bool bHelper = false;
	std::exception_ptr pFailure;
	std::thread Worker([&]()
	{
		hrOle = ::OleInitialize(nullptr);
		if (FAILED(hrOle)) { return; }
		try
		{
			C_SURFACE Surface;
			bRegistered = Surface.Editor.HasDropRegistration();
			bHelper = EditorDropTargetHasHelper(Surface.Target());
			Surface.Editor.DestroyWindow();
			bAfterDestroy = Surface.Editor.HasDropRegistration();
		}
		catch (...) { pFailure = std::current_exception(); }
		::OleUninitialize();
	});
	Worker.join();
	if (pFailure) { std::rethrow_exception(pFailure); }
	REQUIRE(SUCCEEDED(hrOle));
	REQUIRE(bRegistered);
	REQUIRE(bHelper);
	REQUIRE_FALSE(bAfterDestroy);
}

// 대응 원본 없음. 원본 Qt 는 탐색기의 끌기 그림을 셸 도우미로 그린다.
TEST_CASE("W5 drop target forwards the drag to the shell drag image helper", "[W5-drop]")
{
	std::vector<std::string> Log;
	C_FAKE_HELPER Helper(Log);
	const HWND hWindow = reinterpret_cast<HWND>(static_cast<INT_PTR>(0x1234));
	S_EDITOR_DROP_HOST Host;
	Host.Over = [](const S_EDITOR_DROP_DATA&, DWORD, POINTL, DWORD) -> DWORD { return(DROPEFFECT_LINK); };
	Host.Drop = [&Log](const S_EDITOR_DROP_DATA&, DWORD, POINTL, DWORD) -> DWORD
		{
			Log.push_back("host drop");
			return(DROPEFFECT_COPY);
		};
	Host.pHelper = &Helper;
	Host.hWindow = hWindow;
	CComPtr<IDropTarget> pTarget;
	pTarget.Attach(CreateEditorDropTarget(std::move(Host)));
	REQUIRE(Helper.nReference == 2);
	const CComPtr<IDataObject> pData = data_of({ unicode_blob(L"x") });

	DWORD nEffect = ALL_EFFECTS;
	REQUIRE(pTarget->DragEnter(pData, MK_LBUTTON, POINTL{ 11, 12 }, &nEffect) == S_OK);
	nEffect = ALL_EFFECTS;
	REQUIRE(pTarget->DragOver(MK_LBUTTON, POINTL{ 13, 14 }, &nEffect) == S_OK);
	REQUIRE(pTarget->DragLeave() == S_OK);
	nEffect = ALL_EFFECTS;
	REQUIRE(pTarget->Drop(pData, MK_LBUTTON, POINTL{ 15, 16 }, &nEffect) == S_OK);

	REQUIRE(Helper.hEntered == hWindow);
	REQUIRE(Helper.pEntered == pData.p);
	REQUIRE(Helper.pDropped == pData.p);
	REQUIRE(Log == std::vector<std::string>{ "enter 11,12 4", "over 13,14 4", "leave", "drop 15,16 1",
		"host drop" });
	pTarget.Release();
	REQUIRE(Helper.nReference == 1);
}

// 대응 원본 없음. 원본 경로 동등성(Windows 대소문자 무시)과 구조 오류 판정이다.
TEST_CASE("W5 dropped paths are inspected and deduplicated", "[W5-drop][WTL-CAP-TI-017]")
{
	{
		C_PAGE Fixture;
		const auto Path = Fixture.File(L"same.txt", std::wstring(L"한 번만"));
		std::wstring sUpper = Path.wstring();
		::CharUpperBuffW(sUpper.data(), static_cast<DWORD>(sUpper.size()));
		REQUIRE(Fixture.Drop({ hdrop_blob({ Path, std::filesystem::path(sUpper), Path }) })
			.All(DROPEFFECT_COPY));
		REQUIRE(Fixture.Bodies() == std::vector<std::string>{ to_utf8(L"한 번만") });
		REQUIRE(Fixture.HasSession());
	}
	{
		C_PAGE Fixture;
		const auto Good = Fixture.File(L"good.txt", std::wstring(L"유효"));
		REQUIRE(std::filesystem::create_directory(Fixture.Directory() / L"folder"));
		Fixture.Drop({ hdrop_blob({ Good, Fixture.Directory() / L"folder", Fixture.Directory() / L"none.txt" }) });
		REQUIRE(Fixture.Cards().empty());
		REQUIRE(Fixture.nPrompts == 0);
		REQUIRE(Fixture.Errors == C_PAGE::Errors_t{ { L"파일 드롭 실패",
			L"판독 실패:\n- folder: 디렉터리는 가져올 수 없습니다.\n- none.txt: 파일이 존재하지 않습니다." } });
	}
}

// 대응 원본 없음. 원본 _file_paths_from_mime 과 Qt 의 URL·글 형식 변환의 분류다.
TEST_CASE("W5 drop data classification", "[W5-drop][WTL-CAP-TI-016][WTL-CAP-TI-017]")
{
	const auto Read = [](std::vector<S_BLOB> _Blobs) { return(ReadEditorDropData(data_of(std::move(_Blobs)))); };

	REQUIRE(Read({}).eKind == E_EDITOR_DROP_KIND::Refused);
	REQUIRE(Read({ unicode_blob(L"") }).eKind == E_EDITOR_DROP_KIND::Refused);
	REQUIRE(Read({ hdrop_blob({}) }).eKind == E_EDITOR_DROP_KIND::Refused);
	REQUIRE(Read({ url_blob(L"https://example.com/a"), unicode_blob(L"https://example.com/a") }).eKind
		== E_EDITOR_DROP_KIND::Refused);
	REQUIRE(Read({ uri_list_blob("# 주석뿐\r\n") }).eKind == E_EDITOR_DROP_KIND::Refused);

	const auto Text = Read({ unicode_blob(L"글") });
	REQUIRE(Text.eKind == E_EDITOR_DROP_KIND::Text);
	REQUIRE(esc(Text.sText) == esc(L"글"));
	REQUIRE(Text.pSource == nullptr);
	const auto Ansi = Read({ ansi_blob("plain") });
	REQUIRE(Ansi.eKind == E_EDITOR_DROP_KIND::Text);
	REQUIRE(esc(Ansi.sText) == "plain");

	const auto Url = Read({ url_blob(L"FILE:///C:/dir/a%20b%ED%95%9C.txt") });
	REQUIRE(Url.eKind == E_EDITOR_DROP_KIND::Files);
	REQUIRE(Url.Paths.size() == 1);
	REQUIRE(esc(Url.Paths.front()) == esc(L"C:\\dir\\a b한.txt"));

	const auto List = Read({ uri_list_blob(
		"# 머리말\r\nfile://server/share/a.txt\r\nfile://localhost/C:/b.txt\r\n") });
	REQUIRE(List.eKind == E_EDITOR_DROP_KIND::Files);
	REQUIRE(List.Paths.size() == 2);
	REQUIRE(esc(List.Paths[0]) == esc(L"\\\\server\\share\\a.txt"));
	REQUIRE(esc(List.Paths[1]) == esc(L"C:\\b.txt"));
}

// 대응 원본 없음. Qt 의 끌기 동작 선택(보조 키·허용 효과)이다.
TEST_CASE("W5 drop effect follows modifiers and allowed effects", "[W5-drop]")
{
	S_EDITOR_DROP_DATA Text;
	Text.eKind = E_EDITOR_DROP_KIND::Text;
	REQUIRE(EditorDropEffect(Text, MK_LBUTTON, ALL_EFFECTS) == DROPEFFECT_COPY);
	REQUIRE(EditorDropEffect(Text, MK_SHIFT, ALL_EFFECTS) == DROPEFFECT_MOVE);
	REQUIRE(EditorDropEffect(Text, MK_CONTROL, ALL_EFFECTS) == DROPEFFECT_COPY);
	REQUIRE(EditorDropEffect(Text, MK_CONTROL | MK_SHIFT, ALL_EFFECTS) == DROPEFFECT_LINK);
	REQUIRE(EditorDropEffect(Text, MK_ALT, ALL_EFFECTS) == DROPEFFECT_LINK);
	REQUIRE(EditorDropEffect(Text, MK_CONTROL | MK_SHIFT, DROPEFFECT_COPY) == DROPEFFECT_COPY);
	REQUIRE(EditorDropEffect(Text, 0, DROPEFFECT_MOVE) == DROPEFFECT_MOVE);
	REQUIRE(EditorDropEffect(Text, 0, DROPEFFECT_NONE) == DROPEFFECT_NONE);

	S_EDITOR_DROP_DATA Own = Text;
	Own.pSource = &Own;
	REQUIRE(EditorDropEffect(Own, MK_LBUTTON, ALL_EFFECTS) == DROPEFFECT_MOVE);
	REQUIRE(EditorDropEffect(Own, MK_CONTROL, ALL_EFFECTS) == DROPEFFECT_COPY);

	S_EDITOR_DROP_DATA Files;
	Files.eKind = E_EDITOR_DROP_KIND::Files;
	REQUIRE(EditorDropEffect(Files, 0, ALL_EFFECTS) == DROPEFFECT_COPY);
	// 파일 끌기에는 이동을 돌려주지 않는다 - 원본 파일이 지워진다.
	REQUIRE(EditorDropEffect(Files, MK_SHIFT, ALL_EFFECTS) == DROPEFFECT_COPY);
	REQUIRE(EditorDropEffect(Files, 0, DROPEFFECT_MOVE) == DROPEFFECT_NONE);

	S_EDITOR_DROP_DATA Refused;
	REQUIRE(EditorDropEffect(Refused, 0, ALL_EFFECTS) == DROPEFFECT_NONE);
}

// 대응 원본 없음. Qt 기본 놓기 동작: 놓은 자리에 넣고 한 번 알리며 한 번에 되돌린다.
TEST_CASE("W5 external text drop inserts at the point as one paste step", "[W5-drop][WTL-CAP-FI-098]")
{
	C_SURFACE Surface;
	Surface.Editor.LoadText(L"ABCDEF", 0);
	// 선택 안에 놓아도 원래 글은 남는다(오프스크린 Qt 실측 par2_ed-drop_probe).
	Surface.Select(0, 4);
	const CComPtr<IDataObject> pData = data_of({ unicode_blob(L"ABCD") });
	REQUIRE(drive(Surface.Target(), Surface.Hwnd(), pData, Surface.Point(2)).All(DROPEFFECT_COPY));

	REQUIRE(Surface.Text() == "ABABCDCDEF");
	REQUIRE(Surface.Selection() == std::pair<std::size_t, std::size_t>{ 6, 6 });
	REQUIRE(Surface.Seen.size() == 1);
	REQUIRE(Surface.Seen.front().eSource == E_TEXT_INPUT_SOURCE::Paste);
	REQUIRE(Surface.Seen.front().nAdded == 4);
	REQUIRE(Surface.Editor.Undo());
	REQUIRE(Surface.Text() == "ABCDEF");
	REQUIRE(Surface.Editor.CursorPosition() == 2);

	// 줄 끝 문자는 하나로 접힌다.
	Surface.Editor.LoadText(L"", 0);
	const CComPtr<IDataObject> pLines = data_of({ unicode_blob(L"a\r\nb") });
	drive(Surface.Target(), Surface.Hwnd(), pLines, Surface.Point(0));
	REQUIRE(Surface.Text() == esc(L"a\nb"));
}

// 대응 원본 없음. Qt startDrag·dropEvent: 지우고 넣기가 한 단계·한 번의 통지다.
TEST_CASE("W5 internal selection drag moves or copies in one step", "[W5-drop]")
{
	struct S_CASE { std::size_t nStart; std::size_t nEnd; std::size_t nTarget; DWORD nKeys; const char* pszText;
		std::size_t nCursor; DWORD nEffect; };
	const S_CASE Cases[] =
	{
		{ 0, 2, 5, MK_LBUTTON, "CDEABF", 5, DROPEFFECT_MOVE },
		{ 4, 6, 1, MK_LBUTTON, "AEFBCD", 3, DROPEFFECT_MOVE },
		{ 1, 4, 2, MK_LBUTTON, "ABCDEF", 4, DROPEFFECT_MOVE },
		{ 0, 2, 5, MK_LBUTTON | MK_CONTROL, "ABCDEABF", 7, DROPEFFECT_COPY },
	};
	for (const S_CASE& Case : Cases)
	{
		CAPTURE(Case.nStart, Case.nEnd, Case.nTarget, Case.nKeys);
		C_SURFACE Surface;
		Surface.Editor.LoadText(L"ABCDEF", 0);
		Surface.Select(Case.nStart, Case.nEnd);
		int nRuns = 0;
		std::wstring sPayload;
		DWORD nOffered = 0;
		DWORD nResult = 0;
		Surface.Editor.SetDragRunner([&](IDataObject* _pData, IDropSource* _pSource, DWORD _nOk,
			DWORD* _pEffect) -> HRESULT
			{
				++nRuns;
				REQUIRE(_pSource != nullptr);
				nOffered = _nOk;
				sPayload = ReadEditorDropData(_pData).sText;
				const POINT Target = Surface.Point(Case.nTarget);
				nResult = drive(Surface.Target(), Surface.Hwnd(), _pData, Target, Case.nKeys, _nOk).nDrop;
				*_pEffect = nResult;
				return(DRAGDROP_S_DROP);
			});
		Surface.DragSelectionFrom(Case.nStart);
		REQUIRE(nRuns == 1);
		REQUIRE(nOffered == (DROPEFFECT_COPY | DROPEFFECT_MOVE));
		REQUIRE(sPayload == std::wstring(L"ABCDEF").substr(Case.nStart, Case.nEnd - Case.nStart));
		REQUIRE(nResult == Case.nEffect);
		REQUIRE(Surface.Text() == Case.pszText);
		REQUIRE(Surface.Selection() == std::pair<std::size_t, std::size_t>{ Case.nCursor, Case.nCursor });
		REQUIRE(Surface.Seen.size() == 1);
		REQUIRE(Surface.Seen.front().eSource == E_TEXT_INPUT_SOURCE::Paste);
		REQUIRE(Surface.Seen.front().nAdded == Case.nEnd - Case.nStart);
		REQUIRE(Surface.Editor.Undo());
		REQUIRE(Surface.Text() == "ABCDEF");
		REQUIRE_FALSE(Surface.Editor.Undo());
	}
}

// 대응 원본 없음. 카드 없는 본문의 내부 이동은 삽입 단계에서 카드를 한 장만 만든다.
TEST_CASE("W5 internal move on a card-less surface creates one card", "[W5-drop]")
{
	C_PAGE Fixture(true);
	const HWND hEditor = Fixture.Hwnd();
	Fixture.Editor().LoadText(L"ABC", 0);
	::SendMessageW(hEditor, EM_SETSEL, 0, 1);
	// 페이지가 건 실행기가 편집면에도 닿는다(SetDragRunner 전달).
	int nRuns = 0;
	Fixture.Page().SetDragRunner([&](IDataObject* _pData, IDropSource*, DWORD _nOk, DWORD* _pEffect) -> HRESULT
		{
			++nRuns;
			*_pEffect = drive(Fixture.Target(), hEditor, _pData, Fixture.Below(), MK_LBUTTON, _nOk).nDrop;
			return(DRAGDROP_S_DROP);
		});
	POINT Press{};
	REQUIRE(Fixture.Editor().PointFromPosition(0, &Press));
	Press.x += 1;
	mouse_down(hEditor, Press);
	mouse_move(hEditor, POINT{ Press.x + 40, Press.y + 40 });
	mouse_up(hEditor, POINT{ Press.x + 40, Press.y + 40 });

	REQUIRE(nRuns == 1);
	REQUIRE(Fixture.Text() == "BCA");
	const auto Cards = Fixture.Cards();
	REQUIRE(Cards.size() == 1);
	REQUIRE(Cards.front().sBody == "BCA");
	REQUIRE(Cards.front().eSource == domain::E_CARD_SOURCE::Paste);
}

// 대응 원본 없음. Qt startDrag: 다른 곳으로 이동하면 선택을 지우고, 복사·취소면 둔다.
TEST_CASE("W5 selection dragged out is erased only after an external move", "[W5-drop]")
{
	struct S_CASE { HRESULT hrRun; DWORD nEffect; const char* pszText; };
	const S_CASE Cases[] =
	{
		{ DRAGDROP_S_DROP, DROPEFFECT_MOVE, "CDEF" },
		{ DRAGDROP_S_DROP, DROPEFFECT_COPY, "ABCDEF" },
		{ DRAGDROP_S_DROP, DROPEFFECT_NONE, "ABCDEF" },
		{ DRAGDROP_S_CANCEL, DROPEFFECT_MOVE, "ABCDEF" },
	};
	for (const S_CASE& Case : Cases)
	{
		CAPTURE(Case.hrRun, Case.nEffect);
		C_SURFACE Surface;
		Surface.Editor.LoadText(L"ABCDEF", 0);
		Surface.Select(0, 2);
		Surface.Editor.SetDragRunner([&](IDataObject*, IDropSource*, DWORD, DWORD* _pEffect) -> HRESULT
			{
				*_pEffect = Case.nEffect;
				return(Case.hrRun);
			});
		Surface.DragSelectionFrom(0);
		REQUIRE(Surface.Text() == Case.pszText);
		if (Surface.Text() == "CDEF")
		{
			REQUIRE(Surface.Seen.size() == 1);
			REQUIRE(Surface.Seen.front().eSource == E_TEXT_INPUT_SOURCE::None);
			REQUIRE(Surface.Seen.front().nAdded == 0);
			REQUIRE(Surface.Editor.Undo());
			REQUIRE(Surface.Text() == "ABCDEF");
		}
		else
		{
			REQUIRE(Surface.Seen.empty());
			REQUIRE(Surface.Selection() == std::pair<std::size_t, std::size_t>{ 0, 2 });
		}
		REQUIRE(::GetCapture() != Surface.Hwnd());
	}
}

// 대응 원본 없음. 끌기 데이터(평문 형식·줄 끝)와 끌기 원본의 진행 판정이다.
TEST_CASE("W5 editor drag payload is plain text and the source ends on release", "[W5-drop]")
{
	C_SURFACE Surface;
	Surface.Editor.LoadText(L"a\nb c", 0);
	Surface.Select(0, 3);
	std::vector<CLIPFORMAT> Formats;
	std::string sAnsi;
	std::wstring sWide;
	HRESULT hrEscape = E_FAIL;
	HRESULT hrRelease = E_FAIL;
	HRESULT hrHold = E_FAIL;
	HRESULT hrFeedback = E_FAIL;
	Surface.Editor.SetDragRunner([&](IDataObject* _pData, IDropSource* _pSource, DWORD, DWORD*) -> HRESULT
		{
			CComPtr<IEnumFORMATETC> pEnum;
			REQUIRE(_pData->EnumFormatEtc(DATADIR_GET, &pEnum) == S_OK);
			FORMATETC Format{};
			while (pEnum->Next(1, &Format, nullptr) == S_OK) { Formats.push_back(Format.cfFormat); }
			for (const CLIPFORMAT nFormat : Formats)
			{
				FORMATETC Wanted{ nFormat, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
				STGMEDIUM Medium{};
				REQUIRE(_pData->GetData(&Wanted, &Medium) == S_OK);
				const void* pBytes = ::GlobalLock(Medium.hGlobal);
				if (nFormat == CF_TEXT) { sAnsi = static_cast<const char*>(pBytes); }
				else { sWide = static_cast<const wchar_t*>(pBytes); }
				::GlobalUnlock(Medium.hGlobal);
				::ReleaseStgMedium(&Medium);
			}
			hrEscape = _pSource->QueryContinueDrag(TRUE, MK_LBUTTON);
			hrRelease = _pSource->QueryContinueDrag(FALSE, 0);
			hrHold = _pSource->QueryContinueDrag(FALSE, MK_LBUTTON);
			hrFeedback = _pSource->GiveFeedback(DROPEFFECT_COPY);
			return(DRAGDROP_S_CANCEL);
		});
	Surface.DragSelectionFrom(0);

	std::vector<CLIPFORMAT> Expected{ CF_UNICODETEXT };
	if (::GetACP() != CP_UTF8) { Expected.push_back(CF_TEXT); }
	REQUIRE(Formats == Expected);
	REQUIRE(esc(sWide) == esc(L"a\r\nb"));
	REQUIRE((::GetACP() == CP_UTF8 || sAnsi == "a\r\nb"));
	REQUIRE(hrEscape == DRAGDROP_S_CANCEL);
	REQUIRE(hrRelease == DRAGDROP_S_DROP);
	REQUIRE(hrHold == S_OK);
	REQUIRE(hrFeedback == DRAGDROP_S_USEDEFAULTCURSORS);
}

// 대응 원본 없음. Qt startDragDistance(10, manhattan) 을 넘어야 끌기다.
TEST_CASE("W5 selection drag starts beyond the manhattan distance", "[W5-drop]")
{
	C_SURFACE Surface;
	Surface.Editor.LoadText(L"ABCDEF GHIJ", 0);
	Surface.Select(0, 11);
	int nRuns = 0;
	Surface.Editor.SetDragRunner([&](IDataObject*, IDropSource*, DWORD, DWORD*) -> HRESULT
		{
			++nRuns;
			return(DRAGDROP_S_CANCEL);
		});
	const LONG nLimit = static_cast<LONG>(10u * ::GetDpiForWindow(Surface.Hwnd()) / 96u);
	const LONG nHalf = nLimit / 2;
	const POINT Press = Surface.Point(2);
	mouse_down(Surface.Hwnd(), Press);
	mouse_move(Surface.Hwnd(), POINT{ Press.x + nLimit, Press.y });
	mouse_move(Surface.Hwnd(), POINT{ Press.x + nHalf, Press.y + (nLimit - nHalf) });
	REQUIRE(nRuns == 0);
	mouse_move(Surface.Hwnd(), POINT{ Press.x + nHalf + 1, Press.y + (nLimit - nHalf) });
	REQUIRE(nRuns == 1);
	// 끌기가 끝난 뒤의 이동은 새 끌기가 아니다.
	mouse_move(Surface.Hwnd(), POINT{ Press.x + 60, Press.y });
	REQUIRE(nRuns == 1);
	REQUIRE(Surface.Selection() == std::pair<std::size_t, std::size_t>{ 0, 11 });
	mouse_up(Surface.Hwnd(), Press);
}

// 대응 원본 없음. Qt 의 끌기 중 삽입 위치 표시다.
TEST_CASE("W5 drop caret follows a text drag only", "[W5-drop]")
{
	C_SURFACE Surface;
	Surface.Editor.LoadText(L"ABCDEF", 0);
	const HWND hEditor = Surface.Hwnd();
	const CComPtr<IDataObject> pText = data_of({ unicode_blob(L"글") });

	drag_enter(Surface.Target(), hEditor, pText, Surface.Point(3));
	REQUIRE(Surface.Editor.DropCaret() == std::size_t{ 3 });
	REQUIRE(Surface.Editor.Render());
	REQUIRE(Surface.Editor.LastFrame().bDropCaretDrawn);
	drag_over(Surface.Target(), hEditor, Surface.Point(5));
	REQUIRE(Surface.Editor.DropCaret() == std::size_t{ 5 });
	// 본문 커서는 움직이지 않는다.
	REQUIRE(Surface.Editor.CursorPosition() == 0);
	REQUIRE(Surface.Target()->DragLeave() == S_OK);
	REQUIRE_FALSE(Surface.Editor.DropCaret().has_value());
	REQUIRE(Surface.Editor.Render());
	REQUIRE_FALSE(Surface.Editor.LastFrame().bDropCaretDrawn);

	drag_enter(Surface.Target(), hEditor, pText, Surface.Point(3));
	drop_at(Surface.Target(), hEditor, pText, Surface.Point(3));
	REQUIRE_FALSE(Surface.Editor.DropCaret().has_value());

	std::size_t nDelivered = 0;
	Surface.Editor.SetFilesDroppedHandler([&nDelivered](const std::vector<std::wstring>&) { ++nDelivered; });
	const CComPtr<IDataObject> pFiles = data_of({ hdrop_blob({ std::filesystem::path(L"C:\\none.txt") }) });
	REQUIRE(drag_enter(Surface.Target(), hEditor, pFiles, Surface.Point(1)) == DROPEFFECT_COPY);
	REQUIRE_FALSE(Surface.Editor.DropCaret().has_value());
	REQUIRE(drop_at(Surface.Target(), hEditor, pFiles, Surface.Point(1)) == DROPEFFECT_COPY);
	REQUIRE(nDelivered == 1);

	// 처리기가 없으면 파일은 받지 않는다.
	Surface.Editor.SetFilesDroppedHandler({});
	REQUIRE(drive(Surface.Target(), hEditor, pFiles, Surface.Point(1)).All(DROPEFFECT_NONE));
}

// 대응 원본 없음. Qt 평문 편집기는 끌기 중 가장자리에서 자동으로 스크롤한다.
TEST_CASE("W5 drag near an edge scrolls the editor", "[W5-drop]")
{
	C_SURFACE Surface;
	std::wstring sLines;
	for (int i = 0; i < 200; ++i) { sLines += L"line\n"; }
	Surface.Editor.LoadText(sLines, 0);
	const HWND hEditor = Surface.Hwnd();
	const SIZE Client = Surface.Client();
	const POINT Bottom{ 40, Client.cy - 2 };
	const POINT Middle{ 40, Client.cy / 2 };
	const POINT Top{ 40, 1 };
	const CComPtr<IDataObject> pText = data_of({ unicode_blob(L"글") });
	const auto Tick = [hEditor]() { ::SendMessageW(hEditor, WM_TIMER, EDITOR_DROP_TIMER_ID, 0); };
	REQUIRE(Surface.Editor.FirstVisibleLine() == 0);

	drag_enter(Surface.Target(), hEditor, pText, Bottom);
	const auto nCaret = Surface.Editor.DropCaret();
	Tick();
	REQUIRE(Surface.Editor.FirstVisibleLine() == 1);
	// 스크롤하면 같은 점 아래의 위치가 바뀐다.
	REQUIRE(Surface.Editor.DropCaret() != nCaret);
	Tick();
	REQUIRE(Surface.Editor.FirstVisibleLine() == 2);
	drag_over(Surface.Target(), hEditor, Middle);
	Tick();
	REQUIRE(Surface.Editor.FirstVisibleLine() == 2);
	drag_over(Surface.Target(), hEditor, Top);
	Tick();
	REQUIRE(Surface.Editor.FirstVisibleLine() == 1);
	REQUIRE(Surface.Target()->DragLeave() == S_OK);
	Tick();
	REQUIRE(Surface.Editor.FirstVisibleLine() == 1);

	// 타이머가 스스로 돈다. 떠나면 멈춘다.
	drag_enter(Surface.Target(), hEditor, pText, Bottom);
	REQUIRE(pynote::harness::wait_until([&Surface]()
		{
			pynote::harness::drain_messages();
			return(Surface.Editor.FirstVisibleLine() >= 3);
		}, std::chrono::milliseconds(3000)));
	REQUIRE(Surface.Target()->DragLeave() == S_OK);
	const std::size_t nStopped = Surface.Editor.FirstVisibleLine();
	const auto Until = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
	while (std::chrono::steady_clock::now() < Until)
	{
		pynote::harness::drain_messages();
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(Surface.Editor.FirstVisibleLine() == nStopped);
}

// 대응 원본 없음. 창이 사라진 뒤 OLE 가 대상 참조를 들고 있어도 호출이 닿지 않는다.
TEST_CASE("W5 editor drop target detaches with its window", "[W5-drop]")
{
	C_SURFACE Surface;
	CComPtr<IDropTarget> pTarget = Surface.Target();
	REQUIRE(pTarget != nullptr);
	const HWND hEditor = Surface.Hwnd();
	const CComPtr<IDataObject> pText = data_of({ unicode_blob(L"글") });
	REQUIRE(drag_enter(pTarget, hEditor, pText, POINT{ 20, 20 }) == DROPEFFECT_COPY);
	Surface.Editor.DestroyWindow();
	REQUIRE(Surface.Editor.DropTargetForTest() == nullptr);
	REQUIRE(drag_over(pTarget, nullptr, POINT{ 20, 20 }) == DROPEFFECT_NONE);
	REQUIRE(drop_at(pTarget, nullptr, pText, POINT{ 20, 20 }) == DROPEFFECT_NONE);
	REQUIRE(Surface.Seen.empty());
}

namespace
{
	// 그린 화면에서 바탕이 아닌 화소가 있는 열이다. FLIP_DISCARD 라 present 앞의 갈고리에서 읽는다.
	std::vector<int> inked_columns(C_TEXT_EDITOR& _Editor)
	{
		std::vector<int> Columns;
		bool bCaptured = false;
		_Editor.SetFrameCaptureHook([&](ID2D1DeviceContext* _pDc)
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
				for (UINT nX = 0; nX < Size.width; ++nX)
				{
					for (UINT nY = 0; nY < Size.height; ++nY)
					{
						UINT32 nPixel = 0;
						std::memcpy(&nPixel, Mapped.bits + static_cast<std::size_t>(nY) * Mapped.pitch + nX * 4ull, 4);
						if (nPixel != nBackground) { Columns.push_back(static_cast<int>(nX)); break; }
					}
				}
				pCopy->Unmap();
				bCaptured = true;
			});
		REQUIRE(_Editor.Render());
		_Editor.SetFrameCaptureHook({});
		REQUIRE(bCaptured);
		return(Columns);
	}
}

// 대응 원본 없음. 가로로 민 화면에서도 삽입 위치 표시는 놓일 글자 자리에 선다.
TEST_CASE("W5 drop caret is drawn at its place in a horizontally scrolled view", "[W5-drop]")
{
	C_SURFACE Surface;
	// 빈칸뿐이라 화면에 잉크는 삽입 위치 표시만 남는다.
	Surface.Editor.LoadText(std::wstring(400, L' '), 0);
	Surface.Editor.SetWrap(false);
	const HWND hEditor = Surface.Hwnd();
	for (int i = 0; i < 10; ++i) { ::SendMessageW(hEditor, WM_HSCROLL, SB_LINERIGHT, 0); }
	REQUIRE(Surface.Editor.HorizontalOffsetDip() > 150.0f);
	REQUIRE(inked_columns(Surface.Editor).empty());

	const CComPtr<IDataObject> pText = data_of({ unicode_blob(L"글") });
	drag_enter(Surface.Target(), hEditor, pText, POINT{ Surface.Client().cx / 2, Surface.Point(0).y });
	REQUIRE(Surface.Editor.DropCaret().has_value());
	const std::size_t nAt = *Surface.Editor.DropCaret();
	const std::vector<int> Columns = inked_columns(Surface.Editor);
	REQUIRE(Surface.Editor.LastFrame().bDropCaretDrawn);
	REQUIRE_FALSE(Columns.empty());
	CHECK(Columns.front() >= Surface.Point(nAt).x - 1);
	CHECK(Columns.back() <= Surface.Point(nAt).x + 1);
	REQUIRE(Surface.Target()->DragLeave() == S_OK);
}
