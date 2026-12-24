#include "CTextEditor.h"
#include "CEditorDropTarget.h"

#include <shellapi.h>
#include <shlobj_core.h>

#include <algorithm>
#include <cstring>
#include <optional>
#include <string_view>
#include <utility>

// RegisterDragDrop·ReleaseStgMedium 은 ole32, DragQueryFileW·SHCreateStdEnumFmtEtc 는 shell32 다.
#pragma comment(lib, "Ole32")
#pragma comment(lib, "Shell32")

namespace
{
	using pynote::core::text::E_EDIT_GROUPING;
	using pynote::core::text::S_EDIT_DELTA;
	using pynote::core::text::S_TEXT_RANGE;

	CLIPFORMAT registered_format(const wchar_t* _pName) noexcept
	{
		return(static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(_pName)));
	}

	FORMATETC global_format(CLIPFORMAT _nFormat) noexcept
	{
		return(FORMATETC{ _nFormat, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL });
	}

	bool has_format(IDataObject* _pData, CLIPFORMAT _nFormat) noexcept
	{
		FORMATETC Format = global_format(_nFormat);
		return(_pData->QueryGetData(&Format) == S_OK);
	}

	std::optional<std::string> read_global(IDataObject* _pData, CLIPFORMAT _nFormat)
	{
		FORMATETC Format = global_format(_nFormat);
		STGMEDIUM Medium{};
		if (FAILED(_pData->GetData(&Format, &Medium))) { return(std::nullopt); }
		std::optional<std::string> Result;
		if (Medium.tymed == TYMED_HGLOBAL && Medium.hGlobal)
		{
			const SIZE_T nBytes = ::GlobalSize(Medium.hGlobal);
			if (const void* pBytes = ::GlobalLock(Medium.hGlobal))
			{
				Result = std::string(static_cast<const char*>(pBytes), nBytes);
				::GlobalUnlock(Medium.hGlobal);
			}
		}
		::ReleaseStgMedium(&Medium);
		return(Result);
	}

	std::wstring widen(std::string_view _sValue, UINT _nCodePage)
	{
		if (_sValue.empty()) { return(std::wstring{}); }
		const int nLength = ::MultiByteToWideChar(_nCodePage, 0, _sValue.data(),
			static_cast<int>(_sValue.size()), nullptr, 0);
		std::wstring Result(static_cast<std::size_t>((std::max)(nLength, 0)), L'\0');
		if (nLength > 0)
		{
			::MultiByteToWideChar(_nCodePage, 0, _sValue.data(), static_cast<int>(_sValue.size()),
				Result.data(), nLength);
		}
		return(Result);
	}

	std::string narrow(std::wstring_view _sValue, UINT _nCodePage)
	{
		if (_sValue.empty()) { return(std::string{}); }
		const int nLength = ::WideCharToMultiByte(_nCodePage, 0, _sValue.data(),
			static_cast<int>(_sValue.size()), nullptr, 0, nullptr, nullptr);
		std::string Result(static_cast<std::size_t>((std::max)(nLength, 0)), '\0');
		if (nLength > 0)
		{
			::WideCharToMultiByte(_nCodePage, 0, _sValue.data(), static_cast<int>(_sValue.size()),
				Result.data(), nLength, nullptr, nullptr);
		}
		return(Result);
	}

	// 첫 NUL 까지다.
	std::wstring wide_from_bytes(const std::string& _Bytes)
	{
		std::wstring Result(_Bytes.size() / sizeof(wchar_t), L'\0');
		if (!Result.empty()) { std::memcpy(Result.data(), _Bytes.data(), Result.size() * sizeof(wchar_t)); }
		Result.resize(::wcsnlen(Result.c_str(), Result.size()));
		return(Result);
	}

	std::string_view until_nul(const std::string& _Bytes) noexcept
	{
		return(std::string_view(_Bytes).substr(0, _Bytes.find('\0')));
	}

	int hex_value(char _c) noexcept
	{
		if (_c >= '0' && _c <= '9') { return(_c - '0'); }
		if (_c >= 'a' && _c <= 'f') { return(_c - 'a' + 10); }
		if (_c >= 'A' && _c <= 'F') { return(_c - 'A' + 10); }
		return(-1);
	}

	// 원본 QUrl.isLocalFile()/toLocalFile() - 스킴이 file 이면 로컬이고 호스트가 있으면 UNC 다.
	std::optional<std::wstring> local_path_from_url(std::wstring_view _sUrl)
	{
		if (_sUrl.size() < 5 || ::_wcsnicmp(_sUrl.data(), L"file:", 5) != 0) { return(std::nullopt); }
		std::wstring_view sRest = _sUrl.substr(5);
		sRest = sRest.substr(0, sRest.find_first_of(L"?#"));
		const std::string sEncoded = narrow(sRest, CP_UTF8);
		std::string sDecoded;
		sDecoded.reserve(sEncoded.size());
		for (std::size_t i = 0; i < sEncoded.size(); ++i)
		{
			if (sEncoded[i] == '%' && i + 2 < sEncoded.size()
				&& hex_value(sEncoded[i + 1]) >= 0 && hex_value(sEncoded[i + 2]) >= 0)
			{
				sDecoded.push_back(static_cast<char>(hex_value(sEncoded[i + 1]) * 16 + hex_value(sEncoded[i + 2])));
				i += 2;
			}
			else { sDecoded.push_back(sEncoded[i]); }
		}
		std::wstring sPath = widen(sDecoded, CP_UTF8);
		if (sPath.starts_with(L"//"))
		{
			const std::size_t nSlash = sPath.find(L'/', 2);
			const std::wstring sHost = sPath.substr(2, nSlash == std::wstring::npos ? nSlash : nSlash - 2);
			if (sHost.empty() || ::_wcsicmp(sHost.c_str(), L"localhost") == 0)
			{
				sPath = nSlash == std::wstring::npos ? std::wstring{} : sPath.substr(nSlash);
			}
		}
		// 드라이브 문자 앞의 '/' 는 뗀다.
		if (sPath.size() >= 3 && sPath[0] == L'/' && sPath[2] == L':') { sPath.erase(0, 1); }
		std::replace(sPath.begin(), sPath.end(), L'/', L'\\');
		if (sPath.empty()) { return(std::nullopt); }
		return(sPath);
	}

	std::vector<std::wstring> read_dropped_files(IDataObject* _pData)
	{
		std::vector<std::wstring> Paths;
		FORMATETC Format = global_format(CF_HDROP);
		STGMEDIUM Medium{};
		if (FAILED(_pData->GetData(&Format, &Medium))) { return(Paths); }
		if (Medium.tymed == TYMED_HGLOBAL && Medium.hGlobal)
		{
			const HDROP hDrop = static_cast<HDROP>(Medium.hGlobal);
			const UINT nCount = ::DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
			for (UINT i = 0; i < nCount; ++i)
			{
				const UINT nLength = ::DragQueryFileW(hDrop, i, nullptr, 0);
				std::wstring sPath(static_cast<std::size_t>(nLength) + 1, L'\0');
				sPath.resize(::DragQueryFileW(hDrop, i, sPath.data(), nLength + 1));
				Paths.push_back(std::move(sPath));
			}
		}
		::ReleaseStgMedium(&Medium);
		return(Paths);
	}

	// 원본 QMimeData.urls() - Qt 의 Windows 변환 순서(CF_HDROP, URL W, URL A)와 text/uri-list 다.
	// 값 없음 = URL 데이터가 아니다. 빈 목록 = URL 이지만 전부 로컬 파일인 목록이 아니다.
	std::optional<std::vector<std::wstring>> read_url_paths(IDataObject* _pData)
	{
		if (has_format(_pData, CF_HDROP)) { return(read_dropped_files(_pData)); }
		const CLIPFORMAT nWideUrl = registered_format(L"UniformResourceLocatorW");
		const CLIPFORMAT nAnsiUrl = registered_format(L"UniformResourceLocator");
		const CLIPFORMAT nUriList = registered_format(L"text/uri-list");
		std::vector<std::wstring> Urls;
		if (has_format(_pData, nWideUrl))
		{
			if (const auto Bytes = read_global(_pData, nWideUrl)) { Urls.push_back(wide_from_bytes(*Bytes)); }
		}
		else if (has_format(_pData, nAnsiUrl))
		{
			if (const auto Bytes = read_global(_pData, nAnsiUrl))
			{
				Urls.push_back(widen(until_nul(*Bytes), CP_ACP));
			}
		}
		else if (has_format(_pData, nUriList))
		{
			if (const auto Bytes = read_global(_pData, nUriList))
			{
				std::string_view sRest = until_nul(*Bytes);
				while (!sRest.empty())
				{
					const std::size_t nEnd = sRest.find_first_of("\r\n");
					const std::string_view sLine = sRest.substr(0, nEnd);
					if (!sLine.empty() && sLine.front() != '#') { Urls.push_back(widen(sLine, CP_UTF8)); }
					sRest.remove_prefix(nEnd == std::string_view::npos ? sRest.size() : nEnd + 1);
				}
			}
		}
		else { return(std::nullopt); }
		std::vector<std::wstring> Paths;
		for (const std::wstring& sUrl : Urls)
		{
			auto sPath = local_path_from_url(sUrl);
			if (!sPath) { return(std::vector<std::wstring>{}); }
			Paths.push_back(std::move(*sPath));
		}
		return(Paths);
	}

	class C_EDITOR_DROP_TARGET final : public IDropTarget
	{
	public:
		explicit C_EDITOR_DROP_TARGET(S_EDITOR_DROP_HOST _Host)
			: m_Host(std::move(_Host)), m_pHelper(m_Host.pHelper) {}

		void Detach() noexcept { m_Host = {}; m_Data = {}; m_pHelper.Release(); m_bDetached = true; }
		bool Attached() const noexcept { return(!m_bDetached); }
		bool HasHelper() const noexcept { return(m_pHelper != nullptr); }

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID _Riid, void** _ppObject) override
		{
			if (!_ppObject) { return(E_POINTER); }
			*_ppObject = nullptr;
			if (_Riid != IID_IUnknown && _Riid != IID_IDropTarget) { return(E_NOINTERFACE); }
			*_ppObject = static_cast<IDropTarget*>(this);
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
		HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* _pData, DWORD _nKeyState, POINTL _Point,
			DWORD* _pEffect) override
		{
			if (!_pEffect) { return(E_POINTER); }
			m_Data = ReadEditorDropData(_pData);
			*_pEffect = m_Host.Over ? m_Host.Over(m_Data, _nKeyState, _Point, *_pEffect) : DROPEFFECT_NONE;
			// 끌기 그림은 셸 도우미가 그린다 - 실패해도 끌어 놓기 자체는 그대로다.
			if (m_pHelper)
			{
				POINT Screen{ _Point.x, _Point.y };
				m_pHelper->DragEnter(m_Host.hWindow, _pData, &Screen, *_pEffect);
			}
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE DragOver(DWORD _nKeyState, POINTL _Point, DWORD* _pEffect) override
		{
			if (!_pEffect) { return(E_POINTER); }
			*_pEffect = m_Host.Over ? m_Host.Over(m_Data, _nKeyState, _Point, *_pEffect) : DROPEFFECT_NONE;
			if (m_pHelper)
			{
				POINT Screen{ _Point.x, _Point.y };
				m_pHelper->DragOver(&Screen, *_pEffect);
			}
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE DragLeave() override
		{
			m_Data = {};
			if (m_Host.Leave) { m_Host.Leave(); }
			if (m_pHelper) { m_pHelper->DragLeave(); }
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE Drop(IDataObject* _pData, DWORD _nKeyState, POINTL _Point,
			DWORD* _pEffect) override
		{
			if (!_pEffect) { return(E_POINTER); }
			const S_EDITOR_DROP_DATA Data = ReadEditorDropData(_pData);
			m_Data = {};
			// 처리(대화상자 가능) 전에 끌기 그림부터 거둔다.
			if (m_pHelper)
			{
				POINT Screen{ _Point.x, _Point.y };
				m_pHelper->Drop(_pData, &Screen, EditorDropEffect(Data, _nKeyState, *_pEffect));
			}
			// 처리 중(오류 대화상자 등)에 컨트롤이 사라질 수 있다 - 함수와 자신을 붙들고 부른다.
			const auto Handle = m_Host.Drop;
			this->AddRef();
			*_pEffect = Handle ? Handle(Data, _nKeyState, _Point, *_pEffect) : DROPEFFECT_NONE;
			this->Release();
			return(S_OK);
		}

	private:
		S_EDITOR_DROP_HOST m_Host;
		S_EDITOR_DROP_DATA m_Data;
		CComPtr<IDropTargetHelper> m_pHelper;
		bool m_bDetached{ false };
		ULONG m_nReference{ 1 };
	};

	// 내부 끌기의 데이터 개체다. 원본 createMimeDataFromSelection 은 평문 말고도 text/html·
	// text/markdown·ODT 를 싣는다.
	// CEILING: 평문만 싣는다 - 서식을 받는 프로그램에는 서식 없는 글이 간다. 상향 경로 = CF_HTML 추가.
	class C_EDITOR_DATA_OBJECT final : public IDataObject, public I_EDITOR_DRAG_SOURCE
	{
	public:
		C_EDITOR_DATA_OBJECT(const void* _pSource, std::wstring _sText)
			: m_pSource(_pSource), m_sText(std::move(_sText))
		{
			m_Formats.push_back(global_format(CF_UNICODETEXT));
			if (::GetACP() != CP_UTF8) { m_Formats.push_back(global_format(CF_TEXT)); }
		}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID _Riid, void** _ppObject) override
		{
			if (!_ppObject) { return(E_POINTER); }
			*_ppObject = nullptr;
			if (_Riid == IID_IUnknown || _Riid == IID_IDataObject)
			{
				*_ppObject = static_cast<IDataObject*>(this);
			}
			else if (_Riid == __uuidof(I_EDITOR_DRAG_SOURCE))
			{
				*_ppObject = static_cast<I_EDITOR_DRAG_SOURCE*>(this);
			}
			else { return(E_NOINTERFACE); }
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
		const void* STDMETHODCALLTYPE SourceEditor() override { return(m_pSource); }

		HRESULT STDMETHODCALLTYPE GetData(FORMATETC* _pFormat, STGMEDIUM* _pMedium) override
		{
			if (!_pFormat || !_pMedium) { return(E_POINTER); }
			*_pMedium = STGMEDIUM{};
			const HRESULT hrQuery = this->QueryGetData(_pFormat);
			if (hrQuery != S_OK) { return(hrQuery); }
			const std::string sAnsi = _pFormat->cfFormat == CF_TEXT ? narrow(m_sText, CP_ACP) : std::string{};
			const void* pSource = _pFormat->cfFormat == CF_TEXT ?
				static_cast<const void*>(sAnsi.c_str()) : static_cast<const void*>(m_sText.c_str());
			const SIZE_T nBytes = _pFormat->cfFormat == CF_TEXT ?
				sAnsi.size() + 1 : (m_sText.size() + 1) * sizeof(wchar_t);
			HGLOBAL hMemory = ::GlobalAlloc(GMEM_MOVEABLE, nBytes);
			if (!hMemory) { return(E_OUTOFMEMORY); }
			void* pTarget = ::GlobalLock(hMemory);
			if (!pTarget) { ::GlobalFree(hMemory); return(E_OUTOFMEMORY); }
			std::memcpy(pTarget, pSource, nBytes);
			::GlobalUnlock(hMemory);
			_pMedium->tymed = TYMED_HGLOBAL;
			_pMedium->hGlobal = hMemory;
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return(E_NOTIMPL); }
		HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* _pFormat) override
		{
			if (!_pFormat) { return(E_POINTER); }
			if ((_pFormat->tymed & TYMED_HGLOBAL) == 0) { return(DV_E_TYMED); }
			if (_pFormat->dwAspect != DVASPECT_CONTENT) { return(DV_E_DVASPECT); }
			const bool bKnown = std::any_of(m_Formats.begin(), m_Formats.end(),
				[_pFormat](const FORMATETC& _Format) { return(_Format.cfFormat == _pFormat->cfFormat); });
			return(bKnown ? S_OK : DV_E_FORMATETC);
		}
		HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* _pOut) override
		{
			if (_pOut) { _pOut->ptd = nullptr; }
			return(E_NOTIMPL);
		}
		HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return(E_NOTIMPL); }
		HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD _nDirection, IEnumFORMATETC** _ppEnum) override
		{
			if (!_ppEnum) { return(E_POINTER); }
			*_ppEnum = nullptr;
			if (_nDirection != DATADIR_GET) { return(E_NOTIMPL); }
			return(::SHCreateStdEnumFmtEtc(static_cast<UINT>(m_Formats.size()), m_Formats.data(), _ppEnum));
		}
		HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override
		{
			return(OLE_E_ADVISENOTSUPPORTED);
		}
		HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return(OLE_E_ADVISENOTSUPPORTED); }
		HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return(OLE_E_ADVISENOTSUPPORTED); }

	private:
		const void* m_pSource;
		std::wstring m_sText;
		std::vector<FORMATETC> m_Formats;
		ULONG m_nReference{ 1 };
	};

	class C_EDITOR_DROP_SOURCE final : public IDropSource
	{
	public:
		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID _Riid, void** _ppObject) override
		{
			if (!_ppObject) { return(E_POINTER); }
			*_ppObject = nullptr;
			if (_Riid != IID_IUnknown && _Riid != IID_IDropSource) { return(E_NOINTERFACE); }
			*_ppObject = static_cast<IDropSource*>(this);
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
		HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL _bEscape, DWORD _nKeyState) override
		{
			if (_bEscape) { return(DRAGDROP_S_CANCEL); }
			if ((_nKeyState & MK_LBUTTON) == 0) { return(DRAGDROP_S_DROP); }
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return(DRAGDROP_S_USEDEFAULTCURSORS); }

	private:
		ULONG m_nReference{ 1 };
	};
}

S_EDITOR_DROP_DATA ReadEditorDropData(IDataObject* _pData)
{
	S_EDITOR_DROP_DATA Result;
	if (!_pData) { return(Result); }
	// 원본: 카드 MIME 이 있으면 글이 함께 실려도 거절한다.
	if (has_format(_pData, registered_format(L"application/x-pynote-card-id"))) { return(Result); }
	// URL 데이터는 함께 실린 글(경로 문자열)로 넘어가지 않는다.
	if (auto Paths = read_url_paths(_pData))
	{
		if (!Paths->empty())
		{
			Result.eKind = E_EDITOR_DROP_KIND::Files;
			Result.Paths = std::move(*Paths);
		}
		return(Result);
	}
	std::wstring sText;
	if (const auto Bytes = read_global(_pData, CF_UNICODETEXT)) { sText = wide_from_bytes(*Bytes); }
	else if (const auto Ansi = read_global(_pData, CF_TEXT)) { sText = widen(until_nul(*Ansi), CP_ACP); }
	if (sText.empty()) { return(Result); }
	CComPtr<I_EDITOR_DRAG_SOURCE> pSource;
	if (SUCCEEDED(_pData->QueryInterface(__uuidof(I_EDITOR_DRAG_SOURCE), reinterpret_cast<void**>(&pSource)))
		&& pSource)
	{
		Result.pSource = pSource->SourceEditor();
	}
	Result.eKind = E_EDITOR_DROP_KIND::Text;
	Result.sText = std::move(sText);
	return(Result);
}

DWORD EditorDropEffect(const S_EDITOR_DROP_DATA& _Data, DWORD _nKeyState, DWORD _nAllowed) noexcept
{
	if (_Data.eKind == E_EDITOR_DROP_KIND::Refused) { return(DROPEFFECT_NONE); }
	const bool bControl = (_nKeyState & MK_CONTROL) != 0;
	const bool bShift = (_nKeyState & MK_SHIFT) != 0;
	// Qt 의 기본 동작: 같은 프로그램의 편집기에서 온 글은 이동, 그 밖에는 복사다.
	DWORD nEffect = _Data.pSource ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
	if (bControl && bShift) { nEffect = DROPEFFECT_LINK; }
	else if (bControl) { nEffect = DROPEFFECT_COPY; }
	else if (bShift) { nEffect = DROPEFFECT_MOVE; }
	else if ((_nKeyState & MK_ALT) != 0) { nEffect = DROPEFFECT_LINK; }
	if ((_nAllowed & nEffect) == 0)
	{
		nEffect = (_nAllowed & DROPEFFECT_COPY) ? DROPEFFECT_COPY :
			(_nAllowed & DROPEFFECT_MOVE) ? DROPEFFECT_MOVE :
			(_nAllowed & DROPEFFECT_LINK) ? DROPEFFECT_LINK : DROPEFFECT_NONE;
	}
	// 파일에 이동을 돌려주면 끌기 원본(탐색기)이 원본 파일을 지운다 - 가져오기는 복사다.
	if (_Data.eKind == E_EDITOR_DROP_KIND::Files && nEffect == DROPEFFECT_MOVE)
	{
		nEffect = (_nAllowed & DROPEFFECT_COPY) ? DROPEFFECT_COPY : DROPEFFECT_NONE;
	}
	return(nEffect);
}

IDropTarget* CreateEditorDropTarget(S_EDITOR_DROP_HOST _Host)
{
	return(new C_EDITOR_DROP_TARGET(std::move(_Host)));
}

IDataObject* CreateEditorDragData(const void* _pSource, const std::wstring& _sText)
{
	return(static_cast<IDataObject*>(new C_EDITOR_DATA_OBJECT(_pSource, _sText)));
}

IDropSource* CreateEditorDropSource()
{
	return(new C_EDITOR_DROP_SOURCE());
}

void DetachEditorDropTarget(IDropTarget* _pTarget) noexcept
{
	if (_pTarget) { static_cast<C_EDITOR_DROP_TARGET*>(_pTarget)->Detach(); }
}

bool IsEditorDropTargetAttached(IDropTarget* _pTarget) noexcept
{
	return(_pTarget && static_cast<C_EDITOR_DROP_TARGET*>(_pTarget)->Attached());
}

bool EditorDropTargetHasHelper(IDropTarget* _pTarget) noexcept
{
	return(_pTarget && static_cast<C_EDITOR_DROP_TARGET*>(_pTarget)->HasHelper());
}

// ---- C_TEXT_EDITOR 의 끌어 놓기 ----

void C_TEXT_EDITOR::SetFilesDroppedHandler(FilesDroppedHandler _Handler)
{
	m_FilesDropped = std::move(_Handler);
}

void C_TEXT_EDITOR::SetDragRunner(EditorDragRunner _Runner)
{
	m_DragRunner = std::move(_Runner);
}

IDropTarget* C_TEXT_EDITOR::DropTargetForTest() const noexcept
{
	return(m_pDropTarget.p);
}

std::optional<std::size_t> C_TEXT_EDITOR::DropCaret() const noexcept
{
	return(m_nDropCaret);
}

bool C_TEXT_EDITOR::HasDropRegistration() const noexcept
{
	return(m_bDropRegistered);
}

void C_TEXT_EDITOR::create_drop_target_()
{
	S_EDITOR_DROP_HOST Host;
	Host.Over = [this](const S_EDITOR_DROP_DATA& _Data, DWORD _nKeyState, POINTL _Point, DWORD _nAllowed)
		{ return(this->drag_over_(_Data, _nKeyState, _Point, _nAllowed)); };
	Host.Leave = [this]() { this->drag_leave_(); };
	Host.Drop = [this](const S_EDITOR_DROP_DATA& _Data, DWORD _nKeyState, POINTL _Point, DWORD _nAllowed)
		{ return(this->drop_(_Data, _nKeyState, _Point, _nAllowed)); };
	// 탐색기 끌기 그림을 유지하는 도우미다. 만들지 못하면(COM 미초기화 등) 없이 진행한다.
	CComPtr<IDropTargetHelper> pHelper;
	if (FAILED(pHelper.CoCreateInstance(CLSID_DragDropHelper, nullptr, CLSCTX_INPROC_SERVER)))
	{
		pHelper.Release();
	}
	Host.pHelper = pHelper;
	Host.hWindow = this->m_hWnd;
	m_pDropTarget.Attach(CreateEditorDropTarget(std::move(Host)));
	// OLE 아파트가 없는 프로세스에서는 실패한다 - 컨트롤의 나머지는 그대로 돈다(카드 목록과 같다).
	m_bDropRegistered = SUCCEEDED(::RegisterDragDrop(this->m_hWnd, m_pDropTarget));
}

void C_TEXT_EDITOR::destroy_drop_target_()
{
	if (m_bDropRegistered)
	{
		::RevokeDragDrop(this->m_hWnd);
		m_bDropRegistered = false;
	}
	this->drag_leave_();
	DetachEditorDropTarget(m_pDropTarget);
	m_pDropTarget.Release();
}

int C_TEXT_EDITOR::drop_scroll_direction_(POINT _ClientPx) const
{
	RECT Client{};
	::GetClientRect(this->m_hWnd, &Client);
	const LONG nBand = this->dip_to_px_((std::min)(this->client_height_dip_() / 3.0f, EDITOR_DROP_SCROLL_BAND_DIP));
	if (_ClientPx.y < nBand) { return(-1); }
	return(_ClientPx.y >= Client.bottom - nBand ? 1 : 0);
}

void C_TEXT_EDITOR::show_drop_caret_(std::size_t _nPosition)
{
	if (m_nDropCaret == _nPosition) { return; }
	m_nDropCaret = _nPosition;
	this->Invalidate(FALSE);
}

DWORD C_TEXT_EDITOR::drag_over_(const S_EDITOR_DROP_DATA& _Data, DWORD _nKeyState, POINTL _Screen,
	DWORD _nAllowed)
{
	DWORD nEffect = EditorDropEffect(_Data, _nKeyState, _nAllowed);
	if (_Data.eKind == E_EDITOR_DROP_KIND::Files && !m_FilesDropped) { nEffect = DROPEFFECT_NONE; }
	// 삽입 위치 표시는 글을 놓을 때만이다 - 원본은 파일 끌기를 Qt 기본 처리에 넘기지 않는다.
	if (nEffect == DROPEFFECT_NONE || _Data.eKind != E_EDITOR_DROP_KIND::Text)
	{
		this->drag_leave_();
		return(nEffect);
	}
	POINT Point{ _Screen.x, _Screen.y };
	::ScreenToClient(this->m_hWnd, &Point);
	m_DropPoint = Point;
	this->show_drop_caret_(this->PositionFromPoint(Point));
	if (this->drop_scroll_direction_(Point) == 0)
	{
		::KillTimer(this->m_hWnd, EDITOR_DROP_TIMER_ID);
		m_bDropTimer = false;
	}
	else if (!m_bDropTimer)
	{
		// 같은 타이머를 다시 걸면 주기가 처음부터 다시 센다.
		m_bDropTimer = ::SetTimer(this->m_hWnd, EDITOR_DROP_TIMER_ID, EDITOR_DROP_SCROLL_MS, nullptr) != 0;
	}
	return(nEffect);
}

void C_TEXT_EDITOR::drag_leave_()
{
	if (this->m_hWnd) { ::KillTimer(this->m_hWnd, EDITOR_DROP_TIMER_ID); }
	m_bDropTimer = false;
	if (m_nDropCaret)
	{
		m_nDropCaret.reset();
		if (this->m_hWnd) { this->Invalidate(FALSE); }
	}
}

// CEILING: 한 번에 한 줄이다. Qt 는 가장자리에서 멀수록 빨라진다 - 상향 경로 = 거리 비례 줄 수.
void C_TEXT_EDITOR::drop_scroll_tick_()
{
	const int nDirection = this->drop_scroll_direction_(m_DropPoint);
	if (!m_nDropCaret || nDirection == 0)
	{
		::KillTimer(this->m_hWnd, EDITOR_DROP_TIMER_ID);
		m_bDropTimer = false;
		return;
	}
	this->scroll_by_(nDirection);
	this->show_drop_caret_(this->PositionFromPoint(m_DropPoint));
}

DWORD C_TEXT_EDITOR::drop_(const S_EDITOR_DROP_DATA& _Data, DWORD _nKeyState, POINTL _Screen,
	DWORD _nAllowed)
{
	this->drag_leave_();
	const DWORD nEffect = EditorDropEffect(_Data, _nKeyState, _nAllowed);
	if (nEffect == DROPEFFECT_NONE) { return(nEffect); }
	if (_Data.eKind == E_EDITOR_DROP_KIND::Files)
	{
		if (!m_FilesDropped) { return(DROPEFFECT_NONE); }
		const FilesDroppedHandler Handler = m_FilesDropped;
		// 처리 결과와 무관하게 받은 것으로 답한다(원본 acceptProposedAction). 뒤에 멤버를 읽지 않는다.
		Handler(_Data.Paths);
		return(nEffect);
	}
	POINT Point{ _Screen.x, _Screen.y };
	::ScreenToClient(this->m_hWnd, &Point);
	this->drop_text_(_Data.sText, this->PositionFromPoint(Point),
		_Data.pSource == this && nEffect == DROPEFFECT_MOVE);
	return(nEffect);
}

// 원본 QWidgetTextControl::dropEvent: 한 편집 블록 안에서 (자기 이동이면) 선택을 먼저 지우고
// 놓은 자리에 넣는다. 되돌리기 한 단계·통지 한 번이고 입력 출처는 붙여넣기다.
void C_TEXT_EDITOR::drop_text_(const std::wstring& _sText, std::size_t _nPosition, bool _bMoveSelection)
{
	std::vector<S_EDIT_DELTA> Deltas;
	std::size_t nPosition = _nPosition;
	m_Buffer.BeginGroup();
	if (_bMoveSelection && m_Buffer.HasSelection())
	{
		const S_TEXT_RANGE Selection = m_Buffer.Selection();
		// 지운 만큼 놓을 자리가 당겨진다. 선택 안에 놓으면 선택 시작이다.
		if (nPosition >= Selection.nEnd) { nPosition -= Selection.nEnd - Selection.nStart; }
		else if (nPosition > Selection.nStart) { nPosition = Selection.nStart; }
		m_Buffer.Erase(Selection, E_EDIT_GROUPING::Block, &Deltas);
	}
	m_Buffer.SetSelection(nPosition, nPosition);
	m_Buffer.Insert(std::u16string(_sText.begin(), _sText.end()), E_EDIT_GROUPING::Block, &Deltas);
	m_Buffer.EndGroup();
	this->apply_change_(Deltas, E_TEXT_INPUT_SOURCE::Paste);
}

// 원본 QWidgetTextControl::startDrag: 복사·이동으로 끌고, 이동인데 자기에게 놓지 않았으면 선택을 지운다.
void C_TEXT_EDITOR::start_selection_drag_()
{
	// 실행기가 없으면 누른 상태를 그대로 둔다(셸만 진짜 ::DoDragDrop 을 건다).
	if (!m_DragRunner || !m_Buffer.HasSelection()) { return; }
	this->end_drag_();
	if (::GetCapture() == this->m_hWnd) { ::ReleaseCapture(); }
	std::wstring sText;
	for (const char16_t cUnit : m_Buffer.PlainText(m_Buffer.Selection()))
	{
		if (cUnit == u'\n') { sText.push_back(L'\r'); }
		sText.push_back(static_cast<wchar_t>(cUnit));
	}
	CComPtr<IDataObject> pData;
	pData.Attach(CreateEditorDragData(this, sText));
	CComPtr<IDropSource> pSource;
	pSource.Attach(CreateEditorDropSource());
	// 끌기 중에 창이 사라지면 대상이 떼어진다 - 그 뒤에는 자신을 건드리지 않는다.
	const CComPtr<IDropTarget> pAlive = m_pDropTarget;
	const EditorDragRunner Runner = m_DragRunner;
	DWORD nEffect = DROPEFFECT_NONE;
	const HRESULT hrRun = Runner(pData, pSource, DROPEFFECT_COPY | DROPEFFECT_MOVE, &nEffect);
	if (!IsEditorDropTargetAttached(pAlive)) { return; }
	// 자기에게 놓은 이동은 놓는 쪽이 이미 옮겼고 선택이 남지 않는다(Qt 의 target != 자신).
	if (hrRun == DRAGDROP_S_DROP && (nEffect & DROPEFFECT_MOVE) != 0 && m_Buffer.HasSelection())
	{
		this->erase_(m_Buffer.Selection(), E_EDIT_GROUPING::Block);
	}
}
