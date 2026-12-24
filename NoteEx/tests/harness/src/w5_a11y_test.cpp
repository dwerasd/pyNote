#include <catch_amalgamated.hpp>

#include <atlbase.h>

#include "CTextEditor.h"
#include "Resource.h"
#include "pynote/harness/win32_harness.h"

#include <imm.h>
// UIA 와 ATL/WTL 헤더는 #undef CreateEvent 앞이다 - 제품 TU 와 같은 순서 계약이다.
#include <uiautomation.h>

#ifdef CreateEvent
#undef CreateEvent
#endif

#include <D2DWrapp/D2DBrushCache.h>
#include <D2DWrapp/D2DDevice.h>
#include <D2DWrapp/D2DText.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cwchar>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#pragma comment(lib, "D2DWrapp")
#pragma comment(lib, "NoteExCore")
#pragma comment(lib, "Ole32")
#pragma comment(lib, "uiautomationcore")

namespace
{
	using pynote::harness::TestWindow;

	constexpr UINT HOST_FOCUS_SELF = WM_APP + 1;
	constexpr UINT HOST_FOCUS_EDITOR = WM_APP + 2;
	constexpr UINT HOST_DESTROY_EDITOR = WM_APP + 3;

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

	// ---- 편집기 창. IME 는 읽기 seam 에 각본을 넣고 실제 WM_IME_* 메시지를 보낸다 ----
	class C_EDITOR_WINDOW
	{
	public:
		C_EDITOR_WINDOW()
			: m_Host(pynote::harness::TestWindowOptions{ L"W5 a11y", 900, 700, true }),
			  m_pScript(std::make_shared<S_IME_SNAPSHOT>()) {}

		~C_EDITOR_WINDOW()
		{
			Editor.SetContentChangedHandler({});
			if (Editor.IsWindow()) { Editor.DestroyWindow(); }
		}

		C_EDITOR_WINDOW(const C_EDITOR_WINDOW&) = delete;
		C_EDITOR_WINDOW& operator=(const C_EDITOR_WINDOW&) = delete;

		bool Open(bool _bServices = false)
		{
			if (_bServices)
			{
				if (!m_Device.Initialize() || !m_Text.Initialize(&m_Device) || !m_Brushes.Initialize(&m_Device))
				{
					return(false);
				}
				Editor.AttachRenderServices(&m_Device, &m_Brushes, &m_Text);
			}
			RECT Frame{ 0, 0, 500, 300 };
			if (Editor.Create(m_Host.hwnd(), Frame, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL,
				WS_EX_CLIENTEDGE, static_cast<UINT>(IDC_DOCUMENT_EDITOR)) == nullptr)
			{
				return(false);
			}
			Editor.SetImeReader([pScript = m_pScript](HWND, LPARAM _lParam, S_IME_SNAPSHOT* _pOut)
				{
					if ((_lParam & GCS_RESULTSTR) != 0) { _pOut->sResult = pScript->sResult; }
					if ((_lParam & GCS_COMPSTR) != 0) { _pOut->sComposition = pScript->sComposition; }
					if ((_lParam & GCS_CURSORPOS) != 0) { _pOut->nCompositionCursor = pScript->nCompositionCursor; }
					return(true);
				});
			Editor.SetContentChangedHandler([this](const S_TEXT_CHANGE& _Change) { Seen.push_back(_Change.eSource); });
			m_Host.set_handler([this](UINT _uMessage, WPARAM, LPARAM, LRESULT& _Result)
				{
					_Result = 0;
					if (_uMessage == HOST_FOCUS_SELF) { ::SetFocus(m_Host.hwnd()); return(true); }
					if (_uMessage == HOST_FOCUS_EDITOR) { ::SetFocus(Editor.m_hWnd); return(true); }
					if (_uMessage == HOST_DESTROY_EDITOR) { Editor.DestroyWindow(); return(true); }
					return(false);
				});
			::SetFocus(Editor.m_hWnd);
			pynote::harness::drain_messages();
			return(true);
		}

		HWND Hwnd() const { return(Editor.m_hWnd); }
		HWND Host() const { return(m_Host.hwnd()); }
		std::string Text() const { return(esc(Editor.PlainText())); }
		std::pair<std::size_t, std::size_t> Selection() const
		{
			return { Editor.Anchor(), Editor.CursorPosition() };
		}
		POINT Point(std::size_t _nPosition)
		{
			POINT Result{ -10000, -10000 };
			CAPTURE(_nPosition);
			REQUIRE(Editor.PointFromPosition(_nPosition, &Result));
			return(Result);
		}

		void Start() { ::SendMessageW(this->Hwnd(), WM_IME_STARTCOMPOSITION, 0, 0); }
		void End() { ::SendMessageW(this->Hwnd(), WM_IME_ENDCOMPOSITION, 0, 0); }
		void Cancel() { ::SendMessageW(this->Hwnd(), WM_IME_COMPOSITION, 0, 0); }
		void Preedit(const std::wstring& _sText)
		{
			m_pScript->sComposition = _sText;
			m_pScript->nCompositionCursor = static_cast<int>(_sText.size());
			::SendMessageW(this->Hwnd(), WM_IME_COMPOSITION, 0, GCS_COMPSTR | GCS_CURSORPOS);
		}
		void Commit(const std::wstring& _sText)
		{
			m_pScript->sResult = _sText;
			::SendMessageW(this->Hwnd(), WM_IME_COMPOSITION, 0, GCS_RESULTSTR);
		}

	private:
		// 선언 순서 = 편집기가 장치 서비스보다 먼저 파괴된다.
		d2d::C_D2D_DEVICE m_Device;
		d2d::C_D2D_TEXT m_Text;
		d2d::C_D2D_BRUSH_CACHE m_Brushes;
		TestWindow m_Host;
		std::shared_ptr<S_IME_SNAPSHOT> m_pScript;

	public:
		C_TEXT_EDITOR Editor;
		std::vector<E_TEXT_INPUT_SOURCE> Seen;
	};

	// ---- 손으로 만든 RECONVERTSTRING ----
	class C_RECONVERT
	{
	public:
		explicit C_RECONVERT(std::size_t _nBytes)
			: m_Bytes((std::max)(_nBytes, sizeof(RECONVERTSTRING)), BYTE{ 0xCD })
		{
			this->Get()->dwSize = static_cast<DWORD>(_nBytes);
		}

		RECONVERTSTRING* Get() { return(reinterpret_cast<RECONVERTSTRING*>(m_Bytes.data())); }
		LRESULT Send(HWND _hWnd, WPARAM _nRequest)
		{
			return(::SendMessageW(_hWnd, WM_IME_REQUEST, _nRequest, reinterpret_cast<LPARAM>(this->Get())));
		}
		std::wstring String()
		{
			const RECONVERTSTRING* p = this->Get();
			return(std::wstring(reinterpret_cast<const wchar_t*>(m_Bytes.data() + p->dwStrOffset), p->dwStrLen));
		}
		std::size_t CompStart() { return(this->Get()->dwCompStrOffset / sizeof(wchar_t)); }
		std::wstring Comp() { return(this->String().substr(this->CompStart(), this->Get()->dwCompStrLen)); }
		void SetComp(std::size_t _nStart, std::size_t _nUnits)
		{
			RECONVERTSTRING* p = this->Get();
			p->dwCompStrOffset = p->dwTargetStrOffset = static_cast<DWORD>(_nStart * sizeof(wchar_t));
			p->dwCompStrLen = p->dwTargetStrLen = static_cast<DWORD>(_nUnits);
		}

	private:
		std::vector<BYTE> m_Bytes;
	};

	// IME 처럼 크기를 먼저 묻고 그만큼 받는다.
	C_RECONVERT request(HWND _hWnd, WPARAM _nRequest)
	{
		const LRESULT nNeeded = ::SendMessageW(_hWnd, WM_IME_REQUEST, _nRequest, 0);
		REQUIRE(nNeeded > 0);
		C_RECONVERT Result(static_cast<std::size_t>(nNeeded));
		REQUIRE(Result.Send(_hWnd, _nRequest) == nNeeded);
		return(Result);
	}

	// ---- UIA: 클라이언트는 다른 스레드(MTA), 편집기는 STA UI 스레드 ----
	struct S_UIA
	{
		IUIAutomation* pAutomation{ nullptr };
		IUIAutomationElement* pElement{ nullptr };
		HWND hEditor{};
		HWND hHost{};
	};

	struct S_UIA_RUN
	{
		bool bOpened{ false };
		bool bElement{ false };
		bool bTimedOut{ false };
		std::string sFailure;
	};

	// _Setup 과 _Client 는 각각 UI 스레드와 클라이언트 스레드에서 돈다. 둘 다 Catch 단언을 쓰지 않는다.
	S_UIA_RUN run_uia(bool _bServices, const std::function<void(C_EDITOR_WINDOW&)>& _Setup,
		const std::function<void(const S_UIA&)>& _Client,
		const std::function<void(C_EDITOR_WINDOW&)>& _After = {})
	{
		S_UIA_RUN Run;
		std::thread Ui([&]()
			{
				const HRESULT hApartment = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
				try
				{
					C_EDITOR_WINDOW Window;
					Run.bOpened = Window.Open(_bServices);
					if (Run.bOpened)
					{
						_Setup(Window);
						std::atomic<bool> bDone{ false };
						const HWND hEditor = Window.Hwnd();
						const HWND hHost = Window.Host();
						std::thread Client([&]()
							{
								const HRESULT hInit = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
								{
									CComPtr<IUIAutomation> pAutomation;
									CComPtr<IUIAutomationElement> pElement;
									if (SUCCEEDED(pAutomation.CoCreateInstance(__uuidof(CUIAutomation)))
										&& SUCCEEDED(pAutomation->ElementFromHandle(hEditor, &pElement)) && pElement)
									{
										Run.bElement = true;
										_Client(S_UIA{ pAutomation, pElement, hEditor, hHost });
									}
								}
								if (SUCCEEDED(hInit)) { ::CoUninitialize(); }
								bDone = true;
							});
						if (pynote::harness::wait_until([&]() { return(bDone.load()); }, std::chrono::milliseconds(60000)))
						{
							Client.join();
							if (_After) { _After(Window); }
						}
						else
						{
							Run.bTimedOut = true;
							Client.detach();
						}
					}
				}
				catch (const std::exception& _Error) { Run.sFailure = _Error.what(); }
				if (SUCCEEDED(hApartment)) { ::CoUninitialize(); }
			});
		Ui.join();
		return(Run);
	}

	void require_ran(const S_UIA_RUN& _Run)
	{
		CAPTURE(_Run.sFailure);
		REQUIRE(_Run.sFailure.empty());
		REQUIRE(_Run.bOpened);
		REQUIRE_FALSE(_Run.bTimedOut);
		REQUIRE(_Run.bElement);
	}

	std::wstring bstr_text(const CComBSTR& _sValue)
	{
		return(_sValue.m_str == nullptr ? std::wstring{} : std::wstring(_sValue.m_str, _sValue.Length()));
	}

	std::wstring range_text(IUIAutomationTextRange* _pRange, int _nMaxLength = -1)
	{
		CComBSTR sText;
		if (!_pRange || FAILED(_pRange->GetText(_nMaxLength, &sText))) { return(L"<fail>"); }
		return(bstr_text(sText));
	}

	// "시작,끝 본문". 두 끝은 문서 시작에서 잰 거리다.
	std::string describe(IUIAutomationTextRange* _pRange, IUIAutomationTextRange* _pDocument)
	{
		if (!_pRange || !_pDocument) { return("<null>"); }
		int nStart = -999;
		int nEnd = -999;
		_pRange->CompareEndpoints(TextPatternRangeEndpoint_Start, _pDocument, TextPatternRangeEndpoint_Start, &nStart);
		_pRange->CompareEndpoints(TextPatternRangeEndpoint_End, _pDocument, TextPatternRangeEndpoint_Start, &nEnd);
		return(std::to_string(nStart) + "," + std::to_string(nEnd) + " " + esc(range_text(_pRange)));
	}

	std::string describe_array(IUIAutomationTextRangeArray* _pRanges, IUIAutomationTextRange* _pDocument)
	{
		int nCount = -1;
		if (!_pRanges || FAILED(_pRanges->get_Length(&nCount))) { return("<null>"); }
		CComPtr<IUIAutomationTextRange> pFirst;
		if (nCount > 0) { _pRanges->GetElement(0, &pFirst); }
		return(std::to_string(nCount) + " " + describe(pFirst, _pDocument));
	}

	std::vector<double> range_rects(IUIAutomationTextRange* _pRange)
	{
		std::vector<double> Result;
		SAFEARRAY* pArray = nullptr;
		if (!_pRange || FAILED(_pRange->GetBoundingRectangles(&pArray)) || !pArray) { return(Result); }
		LONG nLower = 0;
		LONG nUpper = -1;
		::SafeArrayGetLBound(pArray, 1, &nLower);
		::SafeArrayGetUBound(pArray, 1, &nUpper);
		for (LONG i = nLower; i <= nUpper; ++i)
		{
			double fValue = 0.0;
			::SafeArrayGetElement(pArray, &i, &fValue);
			Result.push_back(fValue);
		}
		::SafeArrayDestroy(pArray);
		return(Result);
	}

	std::string attribute(IUIAutomationTextRange* _pRange, TEXTATTRIBUTEID _nId)
	{
		CComVariant Value;
		if (FAILED(_pRange->GetAttributeValue(_nId, &Value))) { return("<fail>"); }
		if (Value.vt == VT_BOOL) { return(Value.boolVal != VARIANT_FALSE ? "true" : "false"); }
		if (Value.vt == VT_I4) { return(std::to_string(Value.lVal)); }
		return("vt " + std::to_string(Value.vt));
	}

	// UIA 사건 수집기. 콜백은 UIA 의 스레드에서 온다.
	class C_UIA_EVENTS : public IUIAutomationEventHandler, public IUIAutomationFocusChangedEventHandler
	{
	public:
		explicit C_UIA_EVENTS(HWND _hEditor) : m_hEditor(_hEditor) {}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID _Riid, void** _ppObject) override
		{
			if (_Riid == __uuidof(IUnknown) || _Riid == __uuidof(IUIAutomationEventHandler))
			{
				*_ppObject = static_cast<IUIAutomationEventHandler*>(this);
			}
			else if (_Riid == __uuidof(IUIAutomationFocusChangedEventHandler))
			{
				*_ppObject = static_cast<IUIAutomationFocusChangedEventHandler*>(this);
			}
			else
			{
				*_ppObject = nullptr;
				return(E_NOINTERFACE);
			}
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
		HRESULT STDMETHODCALLTYPE HandleAutomationEvent(IUIAutomationElement*, EVENTID _nId) override
		{
			if (_nId == UIA_Text_TextChangedEventId) { ++nText; }
			if (_nId == UIA_Text_TextSelectionChangedEventId) { ++nSelection; }
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE HandleFocusChangedEvent(IUIAutomationElement* _pSender) override
		{
			UIA_HWND hSender{};
			if (_pSender && SUCCEEDED(_pSender->get_CurrentNativeWindowHandle(&hSender))
				&& reinterpret_cast<HWND>(hSender) == m_hEditor) { ++nFocus; }
			return(S_OK);
		}

		std::atomic<int> nText{ 0 };
		std::atomic<int> nSelection{ 0 };
		std::atomic<int> nFocus{ 0 };

	private:
		HWND m_hEditor{};
		std::atomic<ULONG> m_nReference{ 1 };
	};

	bool wait_above(const std::atomic<int>& _nCount, int _nBefore)
	{
		for (int i = 0; i < 500; ++i)
		{
			if (_nCount.load() > _nBefore) { return(true); }
			::Sleep(10);
		}
		return(false);
	}

	std::wstring numbered_lines(int _nCount)
	{
		std::wstring Result;
		for (int i = 0; i < _nCount; ++i)
		{
			wchar_t Line[16]{};
			::swprintf_s(Line, L"line%03d", i);
			if (i != 0) { Result += L'\n'; }
			Result += Line;
		}
		return(Result);
	}
}

// 대응 원본 없음. 파이썬 시험에는 접근성 검사가 없고 원본 동작은 Qt 6.9.1 UIA 텍스트 제공자가 낸다.
TEST_CASE("W5 uia text pattern reports document selection caret and visible ranges", "[W5-a11y]")
{
	const std::wstring sText = L"alpha beta\ngamma \U0001F600x\n\nlast";
	std::vector<std::string> Log;
	const S_UIA_RUN Run = run_uia(false,
		[&](C_EDITOR_WINDOW& _Window)
		{
			_Window.Editor.LoadText(sText, 0);
			::SendMessageW(_Window.Hwnd(), EM_SETSEL, 3, 3);
		},
		[&](const S_UIA& _Uia)
		{
			CComPtr<IUIAutomationTextPattern> pText;
			CComPtr<IUIAutomationTextPattern2> pText2;
			_Uia.pElement->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&pText));
			_Uia.pElement->GetCurrentPatternAs(UIA_TextPattern2Id, IID_PPV_ARGS(&pText2));
			if (!pText || !pText2) { Log.push_back("텍스트 패턴 없음"); return; }
			SupportedTextSelection eSupported = SupportedTextSelection_None;
			pText->get_SupportedTextSelection(&eSupported);
			Log.push_back(eSupported == SupportedTextSelection_Single ? "single" : "not single");
			CComPtr<IUIAutomationTextRange> pDocument;
			pText->get_DocumentRange(&pDocument);
			Log.push_back(describe(pDocument, pDocument));
			const auto selection = [&]()
			{
				CComPtr<IUIAutomationTextRangeArray> pRanges;
				pText->GetSelection(&pRanges);
				return(describe_array(pRanges, pDocument));
			};
			const auto caret = [&]()
			{
				BOOL bActive = FALSE;
				CComPtr<IUIAutomationTextRange> pRange;
				pText2->GetCaretRange(&bActive, &pRange);
				return(std::string(bActive ? "active " : "inactive ") + describe(pRange, pDocument));
			};
			CComPtr<IUIAutomationTextRangeArray> pVisible;
			pText->GetVisibleRanges(&pVisible);
			Log.push_back(describe_array(pVisible, pDocument));
			Log.push_back(selection());
			Log.push_back(caret());
			Log.push_back(attribute(pDocument, UIA_IsReadOnlyAttributeId));
			Log.push_back(attribute(pDocument, UIA_CaretPositionAttributeId));
			::SendMessageW(_Uia.hEditor, EM_SETSEL, 2, 7);
			Log.push_back(selection());
			Log.push_back(caret());
			::SendMessageW(_Uia.hEditor, EM_SETSEL, 7, 2);
			Log.push_back(selection());
			Log.push_back(caret());
			Log.push_back(esc(range_text(pDocument, 3)));
			// 18 번째 단위는 대리 쌍의 앞쪽이라 통째로 뺀다.
			Log.push_back(esc(range_text(pDocument, 18)));
			::SendMessageW(_Uia.hEditor, EM_SETSEL, 0, 0);
			Log.push_back(attribute(pDocument, UIA_CaretPositionAttributeId));
			::SendMessageW(_Uia.hEditor, EM_SETSEL, static_cast<WPARAM>(-1), 0);
			::SendMessageW(_Uia.hEditor, EM_SETSEL, sText.size(), static_cast<LPARAM>(sText.size()));
			Log.push_back(attribute(pDocument, UIA_CaretPositionAttributeId));
			CComPtr<IUIAutomationTextRange> pFound;
			pDocument->FindText(CComBSTR(L"beta"), FALSE, FALSE, &pFound);
			Log.push_back(pFound ? "found" : "not found");
			CComPtr<IUIAutomationElement> pOwner;
			pDocument->GetEnclosingElement(&pOwner);
			UIA_HWND hOwner{};
			if (pOwner) { pOwner->get_CurrentNativeWindowHandle(&hOwner); }
			Log.push_back(reinterpret_cast<HWND>(hOwner) == _Uia.hEditor ? "owner" : "no owner");
		});
	require_ran(Run);
	const std::string sAll = "0,26 " + esc(sText);
	const std::vector<std::string> Expected{ "single", sAll, "1 " + sAll, "1 3,3 ", "active 3,3 ", "false", "0",
		"1 2,7 pha b", "active 7,7 ", "1 2,7 pha b", "active 2,2 ", "alp", esc(L"alpha beta\ngamma "),
		"2", "1", "not found", "owner" };
	REQUIRE(Log == Expected);
}

// 대응 원본 없음. 단위 정의는 Qt 6.9.1 제공자(낱말 = 공백 경계, 줄 = 개행 경계, 문단 = 문서)다.
TEST_CASE("W5 uia text ranges move and compare by character word line and document", "[W5-a11y]")
{
	const std::wstring sText = L"one two  three\nfour five\n\U0001F600z";
	std::vector<std::string> Log;
	const S_UIA_RUN Run = run_uia(false,
		[&](C_EDITOR_WINDOW& _Window) { _Window.Editor.LoadText(sText, 0); },
		[&](const S_UIA& _Uia)
		{
			CComPtr<IUIAutomationTextPattern> pText;
			_Uia.pElement->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&pText));
			if (!pText) { Log.push_back("텍스트 패턴 없음"); return; }
			CComPtr<IUIAutomationTextRange> pDocument;
			pText->get_DocumentRange(&pDocument);
			CComPtr<IUIAutomationTextRange> pRange;
			pDocument->Clone(&pRange);
			int nMoved = 0;
			const auto say = [&](const char* _pszLabel)
			{
				Log.push_back(std::string(_pszLabel) + " " + std::to_string(nMoved) + " " + describe(pRange, pDocument));
				nMoved = 0;
			};
			const auto expand = [&](TextUnit _eUnit) { pRange->ExpandToEnclosingUnit(_eUnit); };
			const auto move = [&](TextUnit _eUnit, int _nCount) { pRange->Move(_eUnit, _nCount, &nMoved); };
			const auto end = [&](TextPatternRangeEndpoint _eEnd, TextUnit _eUnit, int _nCount)
			{
				pRange->MoveEndpointByUnit(_eEnd, _eUnit, _nCount, &nMoved);
			};
			expand(TextUnit_Character); say("char");
			move(TextUnit_Character, 4); say("char+4");
			expand(TextUnit_Word); say("word");
			move(TextUnit_Word, 1); say("word+1");
			move(TextUnit_Word, -2); say("word-2");
			expand(TextUnit_Line); say("line");
			move(TextUnit_Line, 1); say("line+1");
			move(TextUnit_Line, 10); say("line+10");
			move(TextUnit_Line, -10); say("line-10");
			expand(TextUnit_Paragraph); say("paragraph");
			expand(TextUnit_Page); say("page");
			expand(TextUnit_Document); say("document");
			expand(TextUnit_Character);
			move(TextUnit_Character, 25); say("to pair");
			move(TextUnit_Character, 1); say("after pair");
			end(TextPatternRangeEndpoint_End, TextUnit_Character, -1); say("end-1");
			end(TextPatternRangeEndpoint_Start, TextUnit_Character, -1); say("start-1");
			end(TextPatternRangeEndpoint_Start, TextUnit_Word, 5); say("start past end");
			pRange->MoveEndpointByRange(TextPatternRangeEndpoint_Start, pDocument, TextPatternRangeEndpoint_Start);
			pRange->MoveEndpointByRange(TextPatternRangeEndpoint_End, pDocument, TextPatternRangeEndpoint_Start);
			say("collapsed");
			move(TextUnit_Word, 2); say("caret word+2");

			CComPtr<IUIAutomationTextRange> pOther;
			pRange->Clone(&pOther);
			BOOL bSame = FALSE;
			pRange->Compare(pOther, &bSame);
			Log.push_back(bSame ? "same" : "different");
			pOther->Move(TextUnit_Character, 1, &nMoved);
			pRange->Compare(pOther, &bSame);
			Log.push_back(bSame ? "same" : "different");
			int nOrder = 99;
			pRange->CompareEndpoints(TextPatternRangeEndpoint_Start, pOther, TextPatternRangeEndpoint_Start, &nOrder);
			Log.push_back("order " + std::to_string(nOrder));

			const auto selected = [&]()
			{
				DWORD nStart = 0;
				DWORD nEnd = 0;
				::SendMessageW(_Uia.hEditor, EM_GETSEL, reinterpret_cast<WPARAM>(&nStart), reinterpret_cast<LPARAM>(&nEnd));
				Log.push_back("selected " + std::to_string(nStart) + "," + std::to_string(nEnd));
			};
			expand(TextUnit_Word);
			pRange->Select();
			selected();
			pOther->ExpandToEnclosingUnit(TextUnit_Word);
			pOther->Move(TextUnit_Word, -2, &nMoved);
			pOther->AddToSelection();
			selected();
			pOther->RemoveFromSelection();
			selected();
			CComPtr<IUIAutomationElementArray> pChildren;
			int nChildren = -1;
			if (SUCCEEDED(pRange->GetChildren(&pChildren)) && pChildren) { pChildren->get_Length(&nChildren); }
			Log.push_back("children " + std::to_string(nChildren));
		});
	require_ran(Run);
	const std::string sAll = "0,28 " + esc(sText);
	const std::string sFirst = "0,15 " + esc(L"one two  three\n");
	const std::vector<std::string> Expected{
		"char 0 0,1 o", "char+4 4 4,5 t", "word 0 4,9 two  ", "word+1 1 9,15 " + esc(L"three\n"),
		"word-2 -2 0,4 one ", "line 0 " + sFirst, "line+1 1 15,25 " + esc(L"four five\n"),
		"line+10 1 25,28 " + esc(L"\U0001F600z"), "line-10 -2 " + sFirst, "paragraph 0 " + sAll,
		"page 0 " + sAll, "document 0 " + sAll, "to pair 25 25,27 " + esc(L"\U0001F600"), "after pair 1 27,28 z",
		"end-1 -1 27,27 ", "start-1 -1 25,27 " + esc(L"\U0001F600"), "start past end 1 28,28 ", "collapsed 0 0,0 ",
		"caret word+2 2 9,9 ", "same", "different", "order -1", "selected 9,15", "selected 0,4",
		"selected 4,4", "children 0" };
	REQUIRE(Log == Expected);
}

// 대응 원본 없음. ITextRangeProvider::Move 계약 - 옮기지 못하면 글자가 있는 범위도 그대로 둔다.
TEST_CASE("W5 uia move that moves nothing leaves the range unchanged", "[W5-a11y]")
{
	std::vector<std::string> Log;
	const S_UIA_RUN Run = run_uia(false,
		[&](C_EDITOR_WINDOW& _Window) { _Window.Editor.LoadText(L"abc\ndefg", 0); },
		[&](const S_UIA& _Uia)
		{
			CComPtr<IUIAutomationTextPattern> pText;
			_Uia.pElement->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&pText));
			if (!pText) { Log.push_back("텍스트 패턴 없음"); return; }
			CComPtr<IUIAutomationTextRange> pDocument;
			pText->get_DocumentRange(&pDocument);
			CComPtr<IUIAutomationTextRange> pRange;
			pDocument->Clone(&pRange);
			int nMoved = 99;
			const auto say = [&]()
			{
				Log.push_back(std::to_string(nMoved) + " " + describe(pRange, pDocument));
				nMoved = 99;
			};
			pRange->ExpandToEnclosingUnit(TextUnit_Line);
			pRange->Move(TextUnit_Line, 1, &nMoved); say();
			pRange->MoveEndpointByUnit(TextPatternRangeEndpoint_Start, TextUnit_Character, 1, &nMoved);
			// 마지막 줄의 일부 - 뒤로 갈 줄이 없다.
			pRange->Move(TextUnit_Line, 1, &nMoved); say();
			pRange->Move(TextUnit_Line, -1, &nMoved); say();
			pRange->MoveEndpointByUnit(TextPatternRangeEndpoint_End, TextUnit_Character, -1, &nMoved);
			// 첫 줄의 일부 - 앞으로 갈 줄이 없다.
			pRange->Move(TextUnit_Line, -1, &nMoved); say();
		});
	require_ran(Run);
	const std::vector<std::string> Expected{ "1 4,8 defg", "0 5,8 efg", "-1 0,4 " + esc(L"abc\n"), "0 0,3 abc" };
	REQUIRE(Log == Expected);
}

// 대응 원본 없음. 좌표·사각형·스크롤은 원본 UIA 제공자의 RangeFromPoint·GetBoundingRectangles·ScrollIntoView 다.
TEST_CASE("W5 uia maps points and rectangles through the drawn layout", "[W5-a11y]")
{
	POINT At43{};
	POINT At40{};
	int nPageLines = 0;
	double fLine = 0.0;
	std::string sPointRange;
	std::vector<double> First;
	std::vector<double> Fifth;
	std::vector<double> Three;
	std::vector<double> Hidden{ -1.0 };
	std::vector<double> Top;
	std::vector<double> Bottom;
	const S_UIA_RUN Run = run_uia(true,
		[&](C_EDITOR_WINDOW& _Window)
		{
			_Window.Editor.LoadText(numbered_lines(100), 0);
			POINT Result{};
			if (_Window.Editor.PointFromPosition(43, &Result)) { At43 = Result; }
			if (_Window.Editor.PointFromPosition(40, &Result)) { At40 = Result; }
			::ClientToScreen(_Window.Hwnd(), &At43);
			::ClientToScreen(_Window.Hwnd(), &At40);
			nPageLines = _Window.Editor.PageLines();
			fLine = _Window.Editor.LineHeightDip() * ::GetDpiForWindow(_Window.Hwnd()) / 96.0;
		},
		[&](const S_UIA& _Uia)
		{
			CComPtr<IUIAutomationTextPattern> pText;
			_Uia.pElement->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&pText));
			if (!pText) { return; }
			CComPtr<IUIAutomationTextRange> pDocument;
			pText->get_DocumentRange(&pDocument);
			CComPtr<IUIAutomationTextRange> pHit;
			pText->RangeFromPoint(At43, &pHit);
			sPointRange = describe(pHit, pDocument);
			CComPtr<IUIAutomationTextRange> pLine;
			pDocument->Clone(&pLine);
			pLine->ExpandToEnclosingUnit(TextUnit_Line);
			First = range_rects(pLine);
			int nMoved = 0;
			pLine->Move(TextUnit_Line, 5, &nMoved);
			Fifth = range_rects(pLine);
			pLine->MoveEndpointByUnit(TextPatternRangeEndpoint_End, TextUnit_Line, 2, &nMoved);
			Three = range_rects(pLine);
			pLine->MoveEndpointByRange(TextPatternRangeEndpoint_End, pLine, TextPatternRangeEndpoint_Start);
			pLine->ExpandToEnclosingUnit(TextUnit_Line);
			pLine->Move(TextUnit_Line, 75, &nMoved);
			Hidden = range_rects(pLine);
			pLine->ScrollIntoView(TRUE);
			Top = range_rects(pLine);
			pLine->ScrollIntoView(FALSE);
			Bottom = range_rects(pLine);
		});
	require_ran(Run);
	REQUIRE(sPointRange == "43,43 ");
	REQUIRE(First.size() == 4);
	REQUIRE(Fifth.size() == 4);
	REQUIRE(std::abs(Fifth[0] - At40.x) <= 1.0);
	REQUIRE(std::abs(Fifth[1] - (First[1] + 5.0 * fLine)) <= 1.5);
	REQUIRE(Fifth[2] > 0.0);
	REQUIRE(std::abs(Fifth[3] - fLine) <= 1.5);
	REQUIRE(Three.size() == 12);
	REQUIRE(Hidden.empty());
	REQUIRE(Top.size() == 4);
	REQUIRE(std::abs(Top[1] - First[1]) <= 1.0);
	REQUIRE(Bottom.size() == 4);
	REQUIRE(nPageLines > 2);
	REQUIRE(std::abs(Bottom[1] - (First[1] + (nPageLines - 1) * fLine)) <= 1.5);
}

// 대응 원본 없음. 원본은 Qt 가 글 변경·선택 변경 사건을 낸다. 초점 사건은 Windows 도 스스로 내므로
// 여기서 제품의 것으로 주장하지 않는다(처리기 등록 성공만 본다).
TEST_CASE("W5 uia raises text changed and selection changed events", "[W5-a11y]")
{
	HRESULT hText = E_FAIL;
	HRESULT hSelection = E_FAIL;
	HRESULT hFocus = E_FAIL;
	bool bSelectOnly = false;
	bool bTyped = false;
	bool bLoadedText = false;
	bool bLoadedSelection = false;
	const S_UIA_RUN Run = run_uia(false,
		[&](C_EDITOR_WINDOW& _Window) { _Window.Editor.LoadText(L"abc", 0); },
		[&](const S_UIA& _Uia)
		{
			CComPtr<C_UIA_EVENTS> pEvents;
			pEvents.Attach(new C_UIA_EVENTS(_Uia.hEditor));
			hText = _Uia.pAutomation->AddAutomationEventHandler(UIA_Text_TextChangedEventId, _Uia.pElement,
				TreeScope_Element, nullptr, pEvents);
			hSelection = _Uia.pAutomation->AddAutomationEventHandler(UIA_Text_TextSelectionChangedEventId,
				_Uia.pElement, TreeScope_Element, nullptr, pEvents);
			hFocus = _Uia.pAutomation->AddFocusChangedEventHandler(nullptr, pEvents);

			int nBefore = pEvents->nSelection;
			::SendMessageW(_Uia.hEditor, EM_SETSEL, 0, 1);
			bSelectOnly = wait_above(pEvents->nSelection, nBefore);
			nBefore = pEvents->nText;
			::SendMessageW(_Uia.hEditor, WM_CHAR, L'z', 1);
			bTyped = wait_above(pEvents->nText, nBefore);
			::Sleep(200);
			const int nText = pEvents->nText;
			const int nSelection = pEvents->nSelection;
			::SendMessageW(_Uia.hEditor, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L"fresh"));
			bLoadedText = wait_above(pEvents->nText, nText);
			bLoadedSelection = wait_above(pEvents->nSelection, nSelection);
			_Uia.pAutomation->RemoveAllEventHandlers();
		});
	require_ran(Run);
	REQUIRE(SUCCEEDED(hText));
	REQUIRE(SUCCEEDED(hSelection));
	REQUIRE(SUCCEEDED(hFocus));
	REQUIRE(bSelectOnly);
	REQUIRE(bTyped);
	REQUIRE(bLoadedText);
	REQUIRE(bLoadedSelection);
}

// 대응 원본 없음. 창이 사라진 뒤에도 클라이언트가 든 참조가 죽은 편집기를 건드리지 않아야 한다.
TEST_CASE("W5 uia references outlive the destroyed editor window", "[W5-a11y]")
{
	std::vector<std::string> Log;
	const S_UIA_RUN Run = run_uia(false,
		[&](C_EDITOR_WINDOW& _Window) { _Window.Editor.LoadText(L"abc", 0); },
		[&](const S_UIA& _Uia)
		{
			CComPtr<IUIAutomationTextPattern> pText;
			CComPtr<IUIAutomationValuePattern> pValue;
			_Uia.pElement->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&pText));
			_Uia.pElement->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&pValue));
			if (!pText || !pValue) { Log.push_back("패턴 없음"); return; }
			CComPtr<IUIAutomationTextRange> pRange;
			pText->get_DocumentRange(&pRange);
			Log.push_back(esc(range_text(pRange)));
			::SendMessageW(_Uia.hHost, HOST_DESTROY_EDITOR, 0, 0);
			const auto say = [&](HRESULT _hResult) { Log.push_back(FAILED(_hResult) ? "failed" : "succeeded"); };
			CComBSTR sText;
			say(pRange->GetText(-1, &sText));
			say(pRange->Select());
			int nMoved = 0;
			say(pRange->Move(TextUnit_Character, 1, &nMoved));
			CComPtr<IUIAutomationTextRange> pDocument;
			say(pText->get_DocumentRange(&pDocument));
			// 값 읽기는 UIA 코어가 사라진 요소에 기본값을 주기도 한다 - 옛 본문이 나오지 않는 것만 본다.
			CComBSTR sValue;
			pValue->get_CurrentValue(&sValue);
			Log.push_back("value [" + esc(bstr_text(sValue)) + "]");
			say(pValue->SetValue(CComBSTR(L"x")));
		});
	require_ran(Run);
	const std::vector<std::string> Expected{ "abc", "failed", "failed", "failed", "failed", "value []", "failed" };
	REQUIRE(Log == Expected);
}

// 대응 원본 없음. 원본 위젯은 비활성이면 비활성으로 보이고 값을 받지 않는다.
TEST_CASE("W5 uia reports a disabled editor and refuses to set its value", "[W5-a11y]")
{
	BOOL bEnabled = TRUE;
	HRESULT hSet = S_OK;
	std::string sAfter;
	const S_UIA_RUN Run = run_uia(false,
		[&](C_EDITOR_WINDOW& _Window)
		{
			_Window.Editor.LoadText(L"keep", 0);
			::EnableWindow(_Window.Hwnd(), FALSE);
		},
		[&](const S_UIA& _Uia)
		{
			_Uia.pElement->get_CurrentIsEnabled(&bEnabled);
			CComPtr<IUIAutomationValuePattern> pValue;
			_Uia.pElement->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&pValue));
			if (pValue) { hSet = pValue->SetValue(CComBSTR(L"x")); }
		},
		[&](C_EDITOR_WINDOW& _Window) { sAfter = _Window.Text(); });
	require_ran(Run);
	REQUIRE(bEnabled == FALSE);
	REQUIRE(FAILED(hSet));
	REQUIRE(sAfter == "keep");
}

// 대응 원본 없음. 원본은 Qt 6.9.1 입력 컨텍스트의 reconvertString 이 낱말을 고른다.
TEST_CASE("W5 reconversion offers the adjacent word and replaces exactly that range in one step", "[W5-a11y]")
{
	C_EDITOR_WINDOW Window;
	REQUIRE(Window.Open());
	const HWND hEditor = Window.Hwnd();
	const std::wstring sText = L"abc 한글 def";
	Window.Editor.LoadText(sText, 6);

	const LRESULT nNeeded = ::SendMessageW(hEditor, WM_IME_REQUEST, IMR_RECONVERTSTRING, 0);
	REQUIRE(nNeeded == static_cast<LRESULT>(sizeof(RECONVERTSTRING) + 11 * sizeof(wchar_t)));
	// 크기만 물었을 때는 아무것도 바꾸지 않는다.
	REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 6, 6 });

	C_RECONVERT Filled(static_cast<std::size_t>(nNeeded));
	REQUIRE(Filled.Send(hEditor, IMR_RECONVERTSTRING) == nNeeded);
	REQUIRE(Filled.Get()->dwVersion == 0);
	REQUIRE(Filled.Get()->dwStrOffset == sizeof(RECONVERTSTRING));
	REQUIRE(esc(Filled.String()) == esc(sText));
	REQUIRE(Filled.Get()->dwCompStrOffset == 4 * sizeof(wchar_t));
	REQUIRE(Filled.Get()->dwTargetStrOffset == 4 * sizeof(wchar_t));
	REQUIRE(Filled.Get()->dwTargetStrLen == 2);
	REQUIRE(esc(Filled.Comp()) == esc(L"한글"));
	REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 4, 6 });

	// IME 가 범위를 "글" 로 좁힌다.
	Filled.SetComp(5, 1);
	REQUIRE(Filled.Send(hEditor, IMR_CONFIRMRECONVERTSTRING) == TRUE);
	REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 5, 6 });

	Window.Start();
	Window.Preedit(L"漢");
	REQUIRE(Window.Editor.IsComposing());
	REQUIRE(Window.Text() == esc(sText));
	REQUIRE(Window.Seen.empty());
	Window.Commit(L"漢");
	Window.End();
	REQUIRE(Window.Text() == esc(L"abc 한漢 def"));
	REQUIRE(Window.Seen == std::vector<E_TEXT_INPUT_SOURCE>{ E_TEXT_INPUT_SOURCE::Typing });
	REQUIRE(Window.Editor.CursorPosition() == 6);
	REQUIRE(Window.Editor.Undo());
	REQUIRE(Window.Text() == esc(sText));
	REQUIRE_FALSE(Window.Editor.Undo());

	// 낱말 중간·머리·끝·뒤의 공백에서 고르는 낱말이다.
	for (const auto& [nCursor, sWord] : std::vector<std::pair<std::size_t, std::wstring>>{
		{ 4, L"한글" }, { 5, L"한글" }, { 3, L"abc" }, { 0, L"abc" }, { 7, L"def" }, { 10, L"def" } })
	{
		CAPTURE(nCursor);
		Window.Editor.LoadText(sText, nCursor);
		C_RECONVERT Word = request(hEditor, IMR_RECONVERTSTRING);
		REQUIRE(esc(Word.Comp()) == esc(sWord));
	}
}

// 대응 원본 없음. 선택이 있으면 그 선택이 대상이다(원본 Qt 는 선택을 무시한다 - 보고한 차이).
TEST_CASE("W5 reconversion keeps a selected syllable as the target and accepts a direct result", "[W5-a11y]")
{
	C_EDITOR_WINDOW Window;
	REQUIRE(Window.Open());
	const HWND hEditor = Window.Hwnd();
	Window.Editor.LoadText(L"가나다", 0);
	::SendMessageW(hEditor, EM_SETSEL, 1, 2);
	C_RECONVERT Filled = request(hEditor, IMR_RECONVERTSTRING);
	REQUIRE(esc(Filled.Comp()) == esc(L"나"));
	REQUIRE(Filled.CompStart() == 1);
	Window.Commit(L"那");
	REQUIRE(Window.Text() == esc(L"가那다"));
	REQUIRE(Window.Seen == std::vector<E_TEXT_INPUT_SOURCE>{ E_TEXT_INPUT_SOURCE::Typing });
	REQUIRE(Window.Editor.Undo());
	REQUIRE(Window.Text() == esc(L"가나다"));
	REQUIRE_FALSE(Window.Editor.Undo());

	// 문단을 넘는 선택은 대상이 될 수 없어 커서 문단의 낱말을 고른다.
	Window.Editor.LoadText(L"한\n글", 0);
	::SendMessageW(hEditor, EM_SETSEL, 0, 3);
	C_RECONVERT Across = request(hEditor, IMR_RECONVERTSTRING);
	REQUIRE(esc(Across.String()) == esc(L"글"));
	REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 2, 3 });
}

// 대응 원본 없음. 줄 것이 없거나 버퍼가 작으면 0 이고 아무것도 바꾸지 않는다.
TEST_CASE("W5 reconversion refuses an empty paragraph a composition a short buffer and a stale reply", "[W5-a11y]")
{
	C_EDITOR_WINDOW Window;
	REQUIRE(Window.Open());
	const HWND hEditor = Window.Hwnd();
	const auto ask = [hEditor](WPARAM _nRequest) { return(::SendMessageW(hEditor, WM_IME_REQUEST, _nRequest, 0)); };
	REQUIRE(ask(IMR_RECONVERTSTRING) == 0);
	Window.Editor.LoadText(L"a\n\nb", 2);
	REQUIRE(ask(IMR_RECONVERTSTRING) == 0);
	REQUIRE(ask(IMR_DOCUMENTFEED) == 0);

	Window.Editor.LoadText(L"한글", 2);
	C_RECONVERT Short(sizeof(RECONVERTSTRING) + sizeof(wchar_t));
	REQUIRE(Short.Send(hEditor, IMR_RECONVERTSTRING) == 0);
	REQUIRE(Short.Get()->dwStrLen == 0xCDCDCDCDu);
	REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 2, 2 });

	Window.Start();
	Window.Preedit(L"ㅎ");
	REQUIRE(ask(IMR_RECONVERTSTRING) == 0);
	Window.Cancel();
	Window.End();

	REQUIRE(ask(IMR_CONFIRMRECONVERTSTRING) == 0);
	C_RECONVERT Filled = request(hEditor, IMR_RECONVERTSTRING);
	::SendMessageW(hEditor, EM_SETSEL, 0, 0);
	Filled.SetComp(0, 3);
	REQUIRE(Filled.Send(hEditor, IMR_CONFIRMRECONVERTSTRING) == FALSE);
	Filled.SetComp(0, 0);
	REQUIRE(Filled.Send(hEditor, IMR_CONFIRMRECONVERTSTRING) == FALSE);
	// 넘긴 뒤에 본문이 바뀌었으면 거절한다.
	Filled.SetComp(0, 2);
	Window.Editor.LoadText(L"두글", 0);
	REQUIRE(Filled.Send(hEditor, IMR_CONFIRMRECONVERTSTRING) == FALSE);
	REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 0, 0 });
}

// 대응 원본 없음. 대리 쌍을 쪼개지 않고, 아주 긴 문단은 대상 앞뒤 1024 단위만 싣는다.
TEST_CASE("W5 reconversion never splits a surrogate pair and windows a very long paragraph", "[W5-a11y]")
{
	C_EDITOR_WINDOW Window;
	REQUIRE(Window.Open());
	const HWND hEditor = Window.Hwnd();
	const std::wstring sPair = L"\U00020000";
	Window.Editor.LoadText(sPair + L" x", 2);
	C_RECONVERT Small = request(hEditor, IMR_RECONVERTSTRING);
	REQUIRE(esc(Small.Comp()) == esc(sPair));
	for (const std::size_t nStart : { 0u, 1u })
	{
		CAPTURE(nStart);
		::SendMessageW(hEditor, EM_SETSEL, 3, 3);
		Small.SetComp(nStart, 1);
		REQUIRE(Small.Send(hEditor, IMR_CONFIRMRECONVERTSTRING) == TRUE);
		REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 0, 2 });
	}

	std::wstring sLong;
	const auto add_pairs = [&](int _nCount) { for (int i = 0; i < _nCount; ++i) { sLong += sPair; } };
	add_pairs(1000);
	sLong += L'q';
	add_pairs(250);
	sLong += L'r';
	add_pairs(1000);
	Window.Editor.LoadText(sLong, 0);
	// 창 양 끝(1377·3427)이 대리 쌍 가운데가 되는 선택이다.
	::SendMessageW(hEditor, EM_SETSEL, 2401, 2403);
	C_RECONVERT Windowed = request(hEditor, IMR_RECONVERTSTRING);
	const std::wstring sGiven = Windowed.String();
	REQUIRE(sGiven.size() == 2052);
	REQUIRE(IS_HIGH_SURROGATE(sGiven.front()));
	REQUIRE(IS_LOW_SURROGATE(sGiven.back()));
	REQUIRE(Windowed.CompStart() == 1025);
	REQUIRE(esc(Windowed.Comp()) == esc(sPair));
	Window.Commit(L"X");
	std::wstring sExpected = sLong;
	sExpected.replace(2401, 2, L"X");
	REQUIRE(Window.Editor.PlainText() == sExpected);
	REQUIRE(Window.Editor.Undo());
	REQUIRE(Window.Editor.PlainText() == sLong);

	// 낱말이나 선택이 상한보다 길면 커서 앞 글자만 대상이다.
	const std::wstring sRun(100000, L'a');
	Window.Editor.LoadText(sRun, 50000);
	C_RECONVERT Middle = request(hEditor, IMR_RECONVERTSTRING);
	REQUIRE(Middle.Get()->dwStrLen == 2049);
	REQUIRE(Middle.CompStart() == 1024);
	REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 49999, 50000 });
	::SendMessageW(hEditor, EM_SETSEL, 0, -1);
	C_RECONVERT All = request(hEditor, IMR_RECONVERTSTRING);
	REQUIRE(All.Get()->dwStrLen == 1025);
	REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 99999, 100000 });
}

// 대응 원본 없음. 원본은 문맥 공급·글자 위치 요청에 답하지 않는다(IMM32 편집 컨트롤의 관례를 따른다).
TEST_CASE("W5 reconversion feeds the paragraph and reports composition character positions", "[W5-a11y]")
{
	C_EDITOR_WINDOW Window;
	REQUIRE(Window.Open(true));
	const HWND hEditor = Window.Hwnd();
	Window.Editor.LoadText(L"first\nsecond line", 9);
	C_RECONVERT Feed = request(hEditor, IMR_DOCUMENTFEED);
	REQUIRE(esc(Feed.String()) == "second line");
	REQUIRE(Feed.CompStart() == 3);
	REQUIRE(Feed.Get()->dwCompStrLen == 0);
	REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 9, 9 });

	const double fScale = ::GetDpiForWindow(hEditor) / 96.0;
	const double fLine = Window.Editor.LineHeightDip() * fScale;
	POINT Expected = Window.Point(9);
	::ClientToScreen(hEditor, &Expected);
	IMECHARPOSITION Position{};
	Position.dwSize = sizeof(Position);
	const auto query = [&](DWORD _nCharPos)
	{
		Position.dwCharPos = _nCharPos;
		return(::SendMessageW(hEditor, WM_IME_REQUEST, IMR_QUERYCHARPOSITION, reinterpret_cast<LPARAM>(&Position)));
	};
	REQUIRE(query(0) == 1);
	REQUIRE(std::abs(Position.pt.x - Expected.x) <= 1);
	REQUIRE(std::abs(Position.pt.y - (Expected.y - fLine / 2.0)) <= 1.5);
	REQUIRE(std::abs(Position.cLineHeight - fLine) <= 1.0);
	RECT Document{};
	::GetClientRect(hEditor, &Document);
	::MapWindowPoints(hEditor, nullptr, reinterpret_cast<POINT*>(&Document), 2);
	REQUIRE(::EqualRect(&Position.rcDocument, &Document) != FALSE);

	Window.Start();
	Window.Preedit(L"abc");
	REQUIRE(query(0) == 1);
	const LONG nFirst = Position.pt.x;
	REQUIRE(std::abs(nFirst - Expected.x) <= 1);
	REQUIRE(query(3) == 1);
	const LONG nLast = Position.pt.x;
	REQUIRE(nLast > nFirst);
	REQUIRE(query(100) == 1);
	REQUIRE(Position.pt.x == nLast);
	Window.Cancel();
	Window.End();
	Position.dwSize = sizeof(Position) - 1;
	REQUIRE(query(0) == 0);

	C_EDITOR_WINDOW Bare;
	REQUIRE(Bare.Open(false));
	Position.dwSize = sizeof(Position);
	REQUIRE(::SendMessageW(Bare.Hwnd(), WM_IME_REQUEST, IMR_QUERYCHARPOSITION,
		reinterpret_cast<LPARAM>(&Position)) == 0);
}

// 대응 원본 없음. 재변환 조합은 대상 자리에 겹쳐 보이고 본문은 확정 전까지 그대로다.
TEST_CASE("W5 reconversion composition is shown in place of the target text", "[W5-a11y]")
{
	C_EDITOR_WINDOW Window;
	C_EDITOR_WINDOW Fresh;
	REQUIRE(Window.Open(true));
	REQUIRE(Fresh.Open(true));
	const std::wstring sText = L"AAAA 한글 BBBB";
	Window.Editor.LoadText(sText, 7);
	request(Window.Hwnd(), IMR_RECONVERTSTRING);
	REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 5, 7 });
	Window.Start();
	Window.Preedit(L"漢");
	Fresh.Editor.LoadText(L"AAAA 漢 BBBB", 0);
	const auto require_same = [](POINT _Left, POINT _Right)
	{
		REQUIRE(std::abs(_Left.x - _Right.x) <= 1);
		REQUIRE(_Left.y == _Right.y);
	};
	require_same(Window.Point(12), Fresh.Point(11));
	require_same(Window.Point(7), Fresh.Point(6));
	REQUIRE(Window.Editor.PositionFromPoint(Window.Point(9)) == 9);
	REQUIRE(Window.Editor.Render());
	REQUIRE(Window.Editor.LastFrame().bPreeditDrawn);
	REQUIRE(Window.Text() == esc(sText));
	Window.Cancel();
	Window.End();
	Fresh.Editor.LoadText(sText, 0);
	require_same(Window.Point(12), Fresh.Point(12));
}

// 대응 원본 없음. 취소와 원문 그대로인 확정은 흔적을 남기지 않고, 그 뒤의 선택은 보통 선택이다.
TEST_CASE("W5 reconversion leaves no step on cancel or an unchanged result and then ends", "[W5-a11y]")
{
	C_EDITOR_WINDOW Window;
	REQUIRE(Window.Open());
	const HWND hEditor = Window.Hwnd();
	const std::wstring sText = L"한글 x";
	const auto begin = [&]()
	{
		Window.Editor.LoadText(sText, 2);
		Window.Seen.clear();
		request(hEditor, IMR_RECONVERTSTRING);
		REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 0, 2 });
	};
	// 보통 선택 위의 조합은 선택을 먼저 지운다.
	const auto require_plain_selection = [&]()
	{
		Window.Start();
		Window.Preedit(L"ㅎ");
		REQUIRE(Window.Text() == " x");
		Window.Cancel();
		Window.End();
	};

	begin();
	Window.Start();
	Window.Cancel();
	Window.End();
	REQUIRE(Window.Text() == esc(sText));
	REQUIRE(Window.Seen.empty());
	REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 0, 2 });
	REQUIRE_FALSE(Window.Editor.Undo());
	require_plain_selection();

	begin();
	Window.Commit(L"한글");
	Window.End();
	REQUIRE(Window.Text() == esc(sText));
	REQUIRE(Window.Seen.empty());
	REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 2, 2 });
	REQUIRE_FALSE(Window.Editor.Undo());

	// 다시 고르면 재변환은 끝난다.
	begin();
	::SendMessageW(hEditor, EM_SETSEL, 0, 2);
	require_plain_selection();
}

// 대응 원본 없음. IME 는 END 를 확정보다 먼저 보내기도 한다 - 원문 그대로면 여전히 흔적이 없다.
TEST_CASE("W5 reconversion an unchanged result after the composition ended leaves no step", "[W5-a11y]")
{
	C_EDITOR_WINDOW Window;
	REQUIRE(Window.Open());
	const HWND hEditor = Window.Hwnd();
	const std::wstring sText = L"한글 x";
	const std::pair<std::size_t, std::size_t> Word{ 0, 2 };
	const auto begin = [&]()
	{
		Window.Editor.LoadText(sText, 2);
		Window.Seen.clear();
		request(hEditor, IMR_RECONVERTSTRING);
		REQUIRE(Window.Selection() == Word);
		Window.Start();
		Window.Preedit(L"漢字");
		Window.End();
	};

	// 다시 하기 단계를 하나 남겨 둔다.
	Window.Editor.LoadText(sText, 4);
	::SendMessageW(hEditor, WM_CHAR, L'z', 1);
	REQUIRE(Window.Editor.Undo());
	Window.Editor.SetCursorPosition(2);
	Window.Seen.clear();
	request(hEditor, IMR_RECONVERTSTRING);
	Window.Start();
	Window.Preedit(L"漢字");
	Window.End();
	Window.Commit(L"한글");
	REQUIRE(Window.Text() == esc(sText));
	REQUIRE(Window.Seen.empty());
	REQUIRE(Window.Selection() == std::pair<std::size_t, std::size_t>{ 2, 2 });
	REQUIRE_FALSE(Window.Editor.Undo());
	REQUIRE(Window.Editor.Redo());
	REQUIRE(Window.Text() == esc(sText + L"z"));

	// 다른 글자의 확정은 END 뒤에도 그 낱말을 한 단계로 바꾼다.
	begin();
	Window.Commit(L"韓");
	REQUIRE(Window.Text() == esc(L"韓 x"));
	REQUIRE(Window.Seen == std::vector<E_TEXT_INPUT_SOURCE>{ E_TEXT_INPUT_SOURCE::Typing });
	REQUIRE(Window.Editor.Undo());
	REQUIRE(Window.Text() == esc(sText));

	// 취소로 끝난 뒤의 새 조합은 선택 위의 보통 입력이다.
	begin();
	Window.Seen.clear();
	Window.Start();
	Window.Commit(L"한글");
	REQUIRE(Window.Seen == std::vector<E_TEXT_INPUT_SOURCE>{ E_TEXT_INPUT_SOURCE::Typing });

	// 다시 고른 선택도 보통 선택이다.
	begin();
	::SendMessageW(hEditor, EM_SETSEL, 0, 2);
	Window.Seen.clear();
	Window.Commit(L"한글");
	REQUIRE(Window.Seen == std::vector<E_TEXT_INPUT_SOURCE>{ E_TEXT_INPUT_SOURCE::Typing });
}

// 대응 원본 없음. 조합 글자가 뜨기 전이나 확정이 오기 전의 재변환도 본문을 바꾸면 버린다.
TEST_CASE("W5 reconversion pending when another body loads is cancelled and its late result is dropped", "[W5-a11y]")
{
	C_EDITOR_WINDOW Window;
	REQUIRE(Window.Open());
	const HWND hEditor = Window.Hwnd();
	std::vector<DWORD> Requests;
	Window.Editor.SetImeNotifier([&Requests](HWND, DWORD _nIndex) { Requests.push_back(_nIndex); });
	for (const bool bEnded : { false, true })
	{
		CAPTURE(bEnded);
		Window.Editor.LoadText(L"한글 x", 2);
		Requests.clear();
		request(hEditor, IMR_RECONVERTSTRING);
		if (bEnded)
		{
			Window.Start();
			Window.Preedit(L"漢字");
			Window.End();
		}
		Window.Editor.LoadText(L"새 본문", 0);
		REQUIRE(Requests == std::vector<DWORD>{ CPS_CANCEL });
		Window.Seen.clear();
		Window.Commit(L"漢字");
		REQUIRE(Window.Text() == esc(L"새 본문"));
		REQUIRE(Window.Seen.empty());
		// 다음 조합은 보통대로 들어간다.
		Window.Start();
		Window.Commit(L"가");
		REQUIRE(Window.Text() == esc(L"가새 본문"));
	}

	// 새 재변환 요청의 확정은 조합 시작 없이 와도 받는다.
	Window.Editor.LoadText(L"한글", 2);
	request(hEditor, IMR_RECONVERTSTRING);
	Window.Editor.LoadText(L"두글", 2);
	request(hEditor, IMR_RECONVERTSTRING);
	Window.Commit(L"漢");
	REQUIRE(Window.Text() == esc(L"漢"));
}

// 대응 원본 없음. 접근성 사각형은 가로로 민 화면의 자리를 주고 왼쪽 밖은 잘라 낸다.
TEST_CASE("W5 range rectangles follow the horizontal scroll and are clipped at the left edge", "[W5-a11y]")
{
	C_EDITOR_WINDOW Window;
	REQUIRE(Window.Open(true));
	C_TEXT_EDITOR& Editor = Window.Editor;
	Editor.LoadText(std::wstring(300, L'w'), 0);
	Editor.SetWrap(false);
	for (int i = 0; i < 10; ++i) { ::SendMessageW(Window.Hwnd(), WM_HSCROLL, SB_LINERIGHT, 0); }
	REQUIRE(Editor.HorizontalOffsetDip() > 150.0f);
	const auto first_from = [&Window](LONG _nX)
	{
		std::size_t i = 0;
		while (i < 300 && Window.Point(i).x < _nX) { ++i; }
		return(i);
	};

	// 화면 가운데의 범위.
	const std::size_t nMiddle = first_from(100);
	const std::vector<RECT> Middle = Editor.RangeRects(nMiddle, nMiddle + 3);
	REQUIRE(Middle.size() == 1);
	CHECK(std::abs(Middle[0].left - Window.Point(nMiddle).x) <= 1);
	CHECK(std::abs(Middle[0].right - Window.Point(nMiddle + 3).x) <= 1);

	// 왼쪽 끝에 걸친 범위는 0 에서 시작한다.
	const std::size_t nShown = first_from(1);
	REQUIRE(nShown >= 3);
	REQUIRE(Window.Point(nShown - 3).x < 0);
	const std::vector<RECT> Edge = Editor.RangeRects(nShown - 3, nShown + 3);
	REQUIRE(Edge.size() == 1);
	CHECK(Edge[0].left == 0);
	CHECK(std::abs(Edge[0].right - Window.Point(nShown + 3).x) <= 1);

	// 통째로 왼쪽 밖이면 사각형이 없다.
	CHECK(Editor.RangeRects(0, 3).empty());
}
