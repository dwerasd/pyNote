#include "CTextEditorUia.h"
#include "CTextEditor.h"

#include <uiautomation.h>
#include <icu.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

namespace
{
	constexpr wchar_t EDITOR_ACCESSIBLE_NAME[] = L"본문 편집기";

	C_TEXT_EDITOR* live_editor(const TextEditorLiveness& _pLiveness) noexcept
	{
		C_TEXT_EDITOR* pEditor = _pLiveness ? _pLiveness->load() : nullptr;
		if (!pEditor || !pEditor->IsWindow()) { return(nullptr); }
		// 본문은 UI 스레드 전용이다(UseComThreading 이 호출을 그 스레드로 넘긴다).
		return(::GetWindowThreadProcessId(pEditor->m_hWnd, nullptr) == ::GetCurrentThreadId() ? pEditor : nullptr);
	}

	// ---- 단위. 원본 제공자를 따른다: 낱말 = 공백 경계, 줄 = '\n' 경계, 문단·페이지 = 문서 전체. ----
	// 글자만 원본(UTF-16 한 단위)과 달리 커서 이동과 같은 글자 묶음이다(대리 쌍을 쪼개지 않는다).
	enum class E_UNIT { Character, Word, Line, Document };

	E_UNIT to_unit(TextUnit _eUnit) noexcept
	{
		switch (_eUnit)
		{
		case TextUnit_Character:
			return(E_UNIT::Character);
		case TextUnit_Format:
		case TextUnit_Word:
			return(E_UNIT::Word);
		case TextUnit_Line:
			return(E_UNIT::Line);
		default:
			return(E_UNIT::Document);
		}
	}

	// QChar::isSpace 와 같은 판정이다.
	bool is_space(char16_t _cUnit) noexcept
	{
		if (_cUnit <= 0x7F) { return(_cUnit == u' ' || (_cUnit >= 9 && _cUnit <= 13)); }
		return(_cUnit == 0x85 || (U_GET_GC_MASK(static_cast<UChar32>(_cUnit)) & U_GC_Z_MASK) != 0);
	}

	// _nPosition 보다 뒤의 첫 경계(없으면 끝).
	// CEILING: 낱말·줄 경계는 한 글자씩 훑는다. 거대한 문서의 큰 count 이동은 느리다.
	std::size_t boundary_after(C_TEXT_EDITOR& _Editor, E_UNIT _eUnit, std::size_t _nPosition)
	{
		const std::u16string_view sText = _Editor.Buffer().Raw();
		const std::size_t nLength = sText.size();
		if (_nPosition >= nLength) { return(nLength); }
		switch (_eUnit)
		{
		case E_UNIT::Character:
			return(_Editor.NextCluster(_nPosition));
		case E_UNIT::Word:
			for (std::size_t i = _nPosition + 1; i < nLength; ++i)
			{
				if (!is_space(sText[i]) && is_space(sText[i - 1])) { return(i); }
			}
			return(nLength);
		case E_UNIT::Line:
		{
			const std::size_t nBreak = sText.find(u'\n', _nPosition);
			return(nBreak == std::u16string_view::npos ? nLength : nBreak + 1);
		}
		default:
			return(nLength);
		}
	}

	// _nPosition 보다 앞의 마지막 경계(없으면 0).
	std::size_t boundary_before(C_TEXT_EDITOR& _Editor, E_UNIT _eUnit, std::size_t _nPosition)
	{
		const std::u16string_view sText = _Editor.Buffer().Raw();
		if (_nPosition == 0) { return(0); }
		switch (_eUnit)
		{
		case E_UNIT::Character:
			return(_Editor.PreviousCluster(_nPosition));
		case E_UNIT::Word:
			for (std::size_t i = _nPosition - 1; i > 0; --i)
			{
				if (!is_space(sText[i]) && is_space(sText[i - 1])) { return(i); }
			}
			return(0);
		case E_UNIT::Line:
		{
			if (_nPosition < 2) { return(0); }
			const std::size_t nBreak = sText.rfind(u'\n', _nPosition - 2);
			return(nBreak == std::u16string_view::npos ? 0 : nBreak + 1);
		}
		default:
			return(0);
		}
	}

	// 위치가 속한 단위의 시작. 원본처럼 문서 끝은 마지막 단위에 든다.
	std::size_t unit_start(C_TEXT_EDITOR& _Editor, E_UNIT _eUnit, std::size_t _nPosition)
	{
		const std::size_t nLength = _Editor.Buffer().Length();
		if (nLength == 0) { return(0); }
		return(boundary_before(_Editor, _eUnit, (std::min)(_nPosition, nLength - 1) + 1));
	}

	// _nCount 번 경계를 건넌다. 실제로 건넌 수(부호 포함)를 돌려준다. _nLimit 이상으로는 앞으로 가지 않는다.
	int step_boundaries(C_TEXT_EDITOR& _Editor, E_UNIT _eUnit, std::size_t* _pPosition, int _nCount,
		std::size_t _nLimit)
	{
		int nMoved = 0;
		while (nMoved < _nCount)
		{
			const std::size_t nNext = boundary_after(_Editor, _eUnit, *_pPosition);
			if (nNext == *_pPosition || nNext > _nLimit) { break; }
			*_pPosition = nNext;
			++nMoved;
		}
		while (nMoved > _nCount)
		{
			const std::size_t nPrevious = boundary_before(_Editor, _eUnit, *_pPosition);
			if (nPrevious == *_pPosition) { break; }
			*_pPosition = nPrevious;
			--nMoved;
		}
		return(nMoved);
	}

	HRESULT make_unknown_array(IUnknown* _pElement, SAFEARRAY** _ppOut)
	{
		*_ppOut = ::SafeArrayCreateVector(VT_UNKNOWN, 0, _pElement ? 1 : 0);
		if (!*_ppOut) { return(E_OUTOFMEMORY); }
		if (!_pElement) { return(S_OK); }
		LONG nIndex = 0;
		return(::SafeArrayPutElement(*_ppOut, &nIndex, _pElement));
	}

	IRawElementProviderSimple* make_provider(const TextEditorLiveness& _pLiveness);

	// ---- 텍스트 범위. 본문의 UTF-16 위치 한 쌍이다. ----
	// CEILING: 편집을 따라 움직이지 않는다(원본 제공자와 같다). 쓸 때마다 길이로 자른다.
	class __declspec(uuid("6C1F0C2B-6E55-4D8C-9D53-3F1E5B0E7A41")) C_TEXT_EDITOR_UIA_RANGE final
		: public ITextRangeProvider
	{
	public:
		C_TEXT_EDITOR_UIA_RANGE(TextEditorLiveness _pLiveness, std::size_t _nStart, std::size_t _nEnd)
			: m_pLiveness(std::move(_pLiveness)), m_nStart(_nStart), m_nEnd(_nEnd) {}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID _Riid, void** _ppObject) override
		{
			if (!_ppObject) { return(E_POINTER); }
			*_ppObject = nullptr;
			if (_Riid == IID_IUnknown || _Riid == __uuidof(ITextRangeProvider))
			{
				*_ppObject = static_cast<ITextRangeProvider*>(this);
			}
			else if (_Riid == __uuidof(C_TEXT_EDITOR_UIA_RANGE))
			{
				*_ppObject = this;
			}
			else
			{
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

		HRESULT STDMETHODCALLTYPE Clone(ITextRangeProvider** _ppOut) override
		{
			if (!_ppOut) { return(E_POINTER); }
			*_ppOut = new C_TEXT_EDITOR_UIA_RANGE(m_pLiveness, m_nStart, m_nEnd);
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE Compare(ITextRangeProvider* _pOther, BOOL* _pSame) override
		{
			if (!_pSame) { return(E_POINTER); }
			*_pSame = FALSE;
			const C_TEXT_EDITOR_UIA_RANGE* pOther = ours_(_pOther);
			if (!pOther) { return(E_INVALIDARG); }
			*_pSame = (pOther->m_nStart == m_nStart && pOther->m_nEnd == m_nEnd) ? TRUE : FALSE;
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE CompareEndpoints(TextPatternRangeEndpoint _eEndpoint, ITextRangeProvider* _pOther,
			TextPatternRangeEndpoint _eOtherEndpoint, int* _pResult) override
		{
			if (!_pResult) { return(E_POINTER); }
			*_pResult = 0;
			const C_TEXT_EDITOR_UIA_RANGE* pOther = ours_(_pOther);
			if (!pOther) { return(E_INVALIDARG); }
			*_pResult = static_cast<int>(static_cast<long long>(this->point_(_eEndpoint))
				- static_cast<long long>(pOther->point_(_eOtherEndpoint)));
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE ExpandToEnclosingUnit(TextUnit _eUnit) override
		{
			C_TEXT_EDITOR* pEditor = this->editor_();
			if (!pEditor) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			const E_UNIT eUnit = to_unit(_eUnit);
			m_nStart = unit_start(*pEditor, eUnit, m_nStart);
			m_nEnd = boundary_after(*pEditor, eUnit, m_nStart);
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE FindAttribute(TEXTATTRIBUTEID, VARIANT, BOOL, ITextRangeProvider** _ppOut) override
		{
			if (!_ppOut) { return(E_POINTER); }
			*_ppOut = nullptr;
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE FindText(BSTR, BOOL, BOOL, ITextRangeProvider** _ppOut) override
		{
			// 원본 제공자도 찾지 않는다.
			if (!_ppOut) { return(E_POINTER); }
			*_ppOut = nullptr;
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE GetAttributeValue(TEXTATTRIBUTEID _nAttribute, VARIANT* _pValue) override
		{
			if (!_pValue) { return(E_POINTER); }
			::VariantInit(_pValue);
			C_TEXT_EDITOR* pEditor = this->editor_();
			if (!pEditor) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			if (_nAttribute == UIA_IsReadOnlyAttributeId)
			{
				_pValue->vt = VT_BOOL;
				_pValue->boolVal = VARIANT_FALSE;
			}
			else if (_nAttribute == UIA_CaretPositionAttributeId)
			{
				const std::size_t nCursor = pEditor->Buffer().Cursor();
				_pValue->vt = VT_I4;
				_pValue->lVal = nCursor == 0 ? CaretPosition_BeginningOfLine
					: nCursor == pEditor->Buffer().Length() ? CaretPosition_EndOfLine : CaretPosition_Unknown;
			}
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE GetBoundingRectangles(SAFEARRAY** _ppOut) override
		{
			if (!_ppOut) { return(E_POINTER); }
			*_ppOut = nullptr;
			C_TEXT_EDITOR* pEditor = this->editor_();
			if (!pEditor) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			const std::vector<RECT> Rects = pEditor->RangeRects(m_nStart, m_nEnd);
			*_ppOut = ::SafeArrayCreateVector(VT_R8, 0, static_cast<ULONG>(4 * Rects.size()));
			if (!*_ppOut) { return(E_OUTOFMEMORY); }
			LONG nIndex = 0;
			for (const RECT& Rect : Rects)
			{
				POINT Origin{ Rect.left, Rect.top };
				::ClientToScreen(pEditor->m_hWnd, &Origin);
				double fValues[4] = { static_cast<double>(Origin.x), static_cast<double>(Origin.y),
					static_cast<double>(Rect.right - Rect.left), static_cast<double>(Rect.bottom - Rect.top) };
				for (double& fValue : fValues)
				{
					::SafeArrayPutElement(*_ppOut, &nIndex, &fValue);
					++nIndex;
				}
			}
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE GetEnclosingElement(IRawElementProviderSimple** _ppOut) override
		{
			if (!_ppOut) { return(E_POINTER); }
			*_ppOut = nullptr;
			if (!this->editor_()) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			*_ppOut = make_provider(m_pLiveness);
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE GetText(int _nMaxLength, BSTR* _pText) override
		{
			if (!_pText) { return(E_POINTER); }
			*_pText = nullptr;
			C_TEXT_EDITOR* pEditor = this->editor_();
			if (!pEditor) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			const std::u16string_view sText = pEditor->Buffer().Raw();
			std::size_t nUnits = m_nEnd - m_nStart;
			if (_nMaxLength >= 0 && static_cast<std::size_t>(_nMaxLength) < nUnits)
			{
				nUnits = static_cast<std::size_t>(_nMaxLength);
				// 대리 쌍 가운데서 자르지 않는다.
				if (nUnits > 0 && U16_IS_LEAD(sText[m_nStart + nUnits - 1])) { --nUnits; }
			}
			*_pText = ::SysAllocStringLen(reinterpret_cast<const OLECHAR*>(sText.data() + m_nStart),
				static_cast<UINT>(nUnits));
			return(*_pText ? S_OK : E_OUTOFMEMORY);
		}
		HRESULT STDMETHODCALLTYPE Move(TextUnit _eUnit, int _nCount, int* _pMoved) override
		{
			if (!_pMoved) { return(E_POINTER); }
			*_pMoved = 0;
			C_TEXT_EDITOR* pEditor = this->editor_();
			if (!pEditor) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			const std::size_t nLength = pEditor->Buffer().Length();
			if (nLength == 0 || _nCount == 0) { return(S_OK); }
			const E_UNIT eUnit = to_unit(_eUnit);
			const bool bRange = m_nEnd > m_nStart;
			std::size_t nAt = bRange ? unit_start(*pEditor, eUnit, m_nStart) : m_nStart;
			// 글자가 있는 범위는 문서 끝(빈 단위)으로 가지 않는다.
			*_pMoved = step_boundaries(*pEditor, eUnit, &nAt, _nCount, bRange ? nLength - 1 : nLength);
			// 옮기지 못하면 범위를 그대로 둔다(ITextRangeProvider::Move 계약).
			if (*_pMoved == 0) { return(S_OK); }
			m_nStart = nAt;
			m_nEnd = bRange ? boundary_after(*pEditor, eUnit, nAt) : nAt;
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE MoveEndpointByUnit(TextPatternRangeEndpoint _eEndpoint, TextUnit _eUnit,
			int _nCount, int* _pMoved) override
		{
			if (!_pMoved) { return(E_POINTER); }
			*_pMoved = 0;
			C_TEXT_EDITOR* pEditor = this->editor_();
			if (!pEditor) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			std::size_t nAt = this->point_(_eEndpoint);
			*_pMoved = step_boundaries(*pEditor, to_unit(_eUnit), &nAt, _nCount, pEditor->Buffer().Length());
			this->set_point_(_eEndpoint, nAt);
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE MoveEndpointByRange(TextPatternRangeEndpoint _eEndpoint,
			ITextRangeProvider* _pOther, TextPatternRangeEndpoint _eOtherEndpoint) override
		{
			const C_TEXT_EDITOR_UIA_RANGE* pOther = ours_(_pOther);
			if (!pOther) { return(E_INVALIDARG); }
			this->set_point_(_eEndpoint, pOther->point_(_eOtherEndpoint));
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE Select() override
		{
			C_TEXT_EDITOR* pEditor = this->editor_();
			if (!pEditor) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			::SendMessageW(pEditor->m_hWnd, EM_SETSEL, m_nStart, static_cast<LPARAM>(m_nEnd));
			return(S_OK);
		}
		// 선택은 하나다(원본 제공자와 같다).
		HRESULT STDMETHODCALLTYPE AddToSelection() override { return(this->Select()); }
		HRESULT STDMETHODCALLTYPE RemoveFromSelection() override
		{
			C_TEXT_EDITOR* pEditor = this->editor_();
			if (!pEditor) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			pEditor->SetCursorPosition(pEditor->Buffer().Cursor());
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE ScrollIntoView(BOOL _bAlignToTop) override
		{
			C_TEXT_EDITOR* pEditor = this->editor_();
			if (!pEditor) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			// 아래 맞춤의 기준은 범위의 마지막 글자다 - 줄 범위의 끝은 다음 줄의 머리다.
			const std::size_t nLast = m_nEnd > m_nStart ? m_nEnd - 1 : m_nStart;
			pEditor->ScrollToPosition(_bAlignToTop ? m_nStart : nLast, _bAlignToTop != FALSE);
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE GetChildren(SAFEARRAY** _ppOut) override
		{
			if (!_ppOut) { return(E_POINTER); }
			return(make_unknown_array(nullptr, _ppOut));
		}

	private:
		// 우리 범위가 아니면 nullptr. 호출자가 _pRange 를 들고 있으므로 참조는 바로 놓는다.
		static C_TEXT_EDITOR_UIA_RANGE* ours_(ITextRangeProvider* _pRange)
		{
			void* pRange = nullptr;
			if (!_pRange || FAILED(_pRange->QueryInterface(__uuidof(C_TEXT_EDITOR_UIA_RANGE), &pRange)))
			{
				return(nullptr);
			}
			_pRange->Release();
			return(static_cast<C_TEXT_EDITOR_UIA_RANGE*>(pRange));
		}
		// 살아 있는 편집기를 돌려주고 두 끝을 지금 길이 안으로 자른다.
		C_TEXT_EDITOR* editor_() noexcept
		{
			C_TEXT_EDITOR* pEditor = live_editor(m_pLiveness);
			if (pEditor)
			{
				m_nEnd = (std::min)(m_nEnd, pEditor->Buffer().Length());
				m_nStart = (std::min)(m_nStart, m_nEnd);
			}
			return(pEditor);
		}
		std::size_t point_(TextPatternRangeEndpoint _eEndpoint) const noexcept
		{
			return(_eEndpoint == TextPatternRangeEndpoint_Start ? m_nStart : m_nEnd);
		}
		// 옮긴 끝이 다른 끝을 넘으면 함께 옮긴다.
		void set_point_(TextPatternRangeEndpoint _eEndpoint, std::size_t _nPosition) noexcept
		{
			if (_eEndpoint == TextPatternRangeEndpoint_Start)
			{
				m_nStart = _nPosition;
				m_nEnd = (std::max)(m_nEnd, _nPosition);
			}
			else
			{
				m_nEnd = _nPosition;
				m_nStart = (std::min)(m_nStart, _nPosition);
			}
		}

		TextEditorLiveness m_pLiveness;
		std::size_t m_nStart{ 0 };
		std::size_t m_nEnd{ 0 };
		ULONG m_nReference{ 1 };
	};

	// ---- 요소 ----
	// WM_GETOBJECT 마다 새로 만든다. 원시 포인터 대신 공유 원자 플래그를 들어 창이 죽은 뒤의
	// 참조가 nullptr 을 읽는다(C_CARD_LIST 제공자와 같은 규칙).
	class C_TEXT_EDITOR_UIA_PROVIDER final
		: public IRawElementProviderSimple, public IValueProvider, public ITextProvider2
	{
	public:
		explicit C_TEXT_EDITOR_UIA_PROVIDER(TextEditorLiveness _pLiveness)
			: m_pLiveness(std::move(_pLiveness)) {}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID _Riid, void** _ppObject) override
		{
			if (!_ppObject) { return(E_POINTER); }
			*_ppObject = nullptr;
			if (_Riid == IID_IUnknown || _Riid == __uuidof(IRawElementProviderSimple))
			{
				*_ppObject = static_cast<IRawElementProviderSimple*>(this);
			}
			else if (_Riid == __uuidof(IValueProvider))
			{
				*_ppObject = static_cast<IValueProvider*>(this);
			}
			else if (_Riid == __uuidof(ITextProvider) || _Riid == __uuidof(ITextProvider2))
			{
				*_ppObject = static_cast<ITextProvider2*>(this);
			}
			else
			{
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
		HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions* _pOptions) override
		{
			if (!_pOptions) { return(E_POINTER); }
			// UseComThreading 이 없으면 값 조회·설정이 UI 스레드 밖에서 온다.
			*_pOptions = static_cast<ProviderOptions>(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID _nPatternId, IUnknown** _ppOut) override
		{
			if (!_ppOut) { return(E_POINTER); }
			*_ppOut = nullptr;
			if (!live_editor(m_pLiveness)) { return(S_OK); }
			if (_nPatternId == UIA_ValuePatternId)
			{
				*_ppOut = static_cast<IValueProvider*>(this);
			}
			else if (_nPatternId == UIA_TextPatternId || _nPatternId == UIA_TextPattern2Id)
			{
				*_ppOut = static_cast<ITextProvider2*>(this);
			}
			if (*_ppOut) { this->AddRef(); }
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID _nPropertyId, VARIANT* _pValue) override
		{
			if (!_pValue) { return(E_POINTER); }
			::VariantInit(_pValue);
			C_TEXT_EDITOR* pControl = live_editor(m_pLiveness);
			if (!pControl) { return(S_OK); }
			const auto put_bool = [_pValue](bool _bValue)
			{
				_pValue->vt = VT_BOOL;
				_pValue->boolVal = _bValue ? VARIANT_TRUE : VARIANT_FALSE;
			};
			switch (_nPropertyId)
			{
			case UIA_ControlTypePropertyId:
				_pValue->vt = VT_I4;
				_pValue->lVal = UIA_EditControlTypeId;
				break;
			case UIA_NamePropertyId:
				_pValue->vt = VT_BSTR;
				_pValue->bstrVal = ::SysAllocString(EDITOR_ACCESSIBLE_NAME);
				break;
			case UIA_NativeWindowHandlePropertyId:
				_pValue->vt = VT_I4;
				_pValue->lVal = static_cast<LONG>(reinterpret_cast<LONG_PTR>(pControl->m_hWnd));
				break;
			case UIA_IsKeyboardFocusablePropertyId:
			case UIA_IsControlElementPropertyId:
			case UIA_IsContentElementPropertyId:
				put_bool(true);
				break;
			case UIA_HasKeyboardFocusPropertyId:
				put_bool(::GetFocus() == pControl->m_hWnd);
				break;
			case UIA_IsEnabledPropertyId:
				put_bool(::IsWindowEnabled(pControl->m_hWnd) != FALSE);
				break;
			default:
				break;
			}
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** _ppOut) override
		{
			if (!_ppOut) { return(E_POINTER); }
			*_ppOut = nullptr;
			C_TEXT_EDITOR* pControl = live_editor(m_pLiveness);
			if (!pControl) { return(S_OK); }
			return(::UiaHostProviderFromHwnd(pControl->m_hWnd, _ppOut));
		}

		HRESULT STDMETHODCALLTYPE SetValue(LPCWSTR _pValue) override
		{
			C_TEXT_EDITOR* pControl = live_editor(m_pLiveness);
			if (!pControl) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			if (!::IsWindowEnabled(pControl->m_hWnd)) { return(UIA_E_ELEMENTNOTENABLED); }
			if (!_pValue) { return(E_INVALIDARG); }
			// 전체 선택 뒤 치환 = Block 한 단계, 출처 None.
			::SendMessageW(pControl->m_hWnd, EM_SETSEL, 0, -1);
			::SendMessageW(pControl->m_hWnd, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(_pValue));
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE get_Value(BSTR* _pValue) override
		{
			if (!_pValue) { return(E_POINTER); }
			*_pValue = nullptr;
			C_TEXT_EDITOR* pControl = live_editor(m_pLiveness);
			if (!pControl) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			const std::wstring sText = pControl->PlainText();
			*_pValue = ::SysAllocStringLen(sText.data(), static_cast<UINT>(sText.size()));
			return(*_pValue ? S_OK : E_OUTOFMEMORY);
		}
		HRESULT STDMETHODCALLTYPE get_IsReadOnly(BOOL* _pReadOnly) override
		{
			if (!_pReadOnly) { return(E_POINTER); }
			*_pReadOnly = FALSE;
			return(S_OK);
		}

		HRESULT STDMETHODCALLTYPE GetSelection(SAFEARRAY** _ppOut) override
		{
			if (!_ppOut) { return(E_POINTER); }
			*_ppOut = nullptr;
			C_TEXT_EDITOR* pControl = live_editor(m_pLiveness);
			if (!pControl) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			// 선택이 없으면 커서 자리의 빈 범위다.
			const auto Selection = pControl->Buffer().Selection();
			return(this->wrap_(Selection.nStart, Selection.nEnd, _ppOut));
		}
		HRESULT STDMETHODCALLTYPE GetVisibleRanges(SAFEARRAY** _ppOut) override
		{
			if (!_ppOut) { return(E_POINTER); }
			*_ppOut = nullptr;
			C_TEXT_EDITOR* pControl = live_editor(m_pLiveness);
			if (!pControl) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			// 원본 제공자는 본문 전체를 보이는 것으로 친다.
			return(this->wrap_(0, pControl->Buffer().Length(), _ppOut));
		}
		HRESULT STDMETHODCALLTYPE RangeFromChild(IRawElementProviderSimple*, ITextRangeProvider** _ppOut) override
		{
			if (!_ppOut) { return(E_POINTER); }
			*_ppOut = nullptr;
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE RangeFromPoint(UiaPoint _Point, ITextRangeProvider** _ppOut) override
		{
			if (!_ppOut) { return(E_POINTER); }
			*_ppOut = nullptr;
			C_TEXT_EDITOR* pControl = live_editor(m_pLiveness);
			if (!pControl) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			POINT Client{ static_cast<LONG>(std::lround(_Point.x)), static_cast<LONG>(std::lround(_Point.y)) };
			::ScreenToClient(pControl->m_hWnd, &Client);
			const std::size_t nPosition = pControl->PositionFromPoint(Client);
			*_ppOut = new C_TEXT_EDITOR_UIA_RANGE(m_pLiveness, nPosition, nPosition);
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE get_DocumentRange(ITextRangeProvider** _ppOut) override
		{
			if (!_ppOut) { return(E_POINTER); }
			*_ppOut = nullptr;
			C_TEXT_EDITOR* pControl = live_editor(m_pLiveness);
			if (!pControl) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			*_ppOut = new C_TEXT_EDITOR_UIA_RANGE(m_pLiveness, 0, pControl->Buffer().Length());
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE get_SupportedTextSelection(SupportedTextSelection* _pOut) override
		{
			if (!_pOut) { return(E_POINTER); }
			*_pOut = SupportedTextSelection_Single;
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE RangeFromAnnotation(IRawElementProviderSimple*,
			ITextRangeProvider** _ppOut) override
		{
			if (!_ppOut) { return(E_POINTER); }
			*_ppOut = nullptr;
			return(S_OK);
		}
		HRESULT STDMETHODCALLTYPE GetCaretRange(BOOL* _pActive, ITextRangeProvider** _ppOut) override
		{
			if (!_pActive || !_ppOut) { return(E_POINTER); }
			*_pActive = FALSE;
			*_ppOut = nullptr;
			C_TEXT_EDITOR* pControl = live_editor(m_pLiveness);
			if (!pControl) { return(UIA_E_ELEMENTNOTAVAILABLE); }
			*_pActive = ::GetFocus() == pControl->m_hWnd ? TRUE : FALSE;
			const std::size_t nCursor = pControl->Buffer().Cursor();
			*_ppOut = new C_TEXT_EDITOR_UIA_RANGE(m_pLiveness, nCursor, nCursor);
			return(S_OK);
		}

	private:
		HRESULT wrap_(std::size_t _nStart, std::size_t _nEnd, SAFEARRAY** _ppOut) const
		{
			CComPtr<ITextRangeProvider> pRange;
			pRange.Attach(new C_TEXT_EDITOR_UIA_RANGE(m_pLiveness, _nStart, _nEnd));
			return(make_unknown_array(pRange, _ppOut));
		}

		TextEditorLiveness m_pLiveness;
		ULONG m_nReference{ 1 };
	};

	IRawElementProviderSimple* make_provider(const TextEditorLiveness& _pLiveness)
	{
		return(new C_TEXT_EDITOR_UIA_PROVIDER(_pLiveness));
	}
}

LRESULT ReturnTextEditorProvider(HWND _hWnd, WPARAM _wParam, LPARAM _lParam, const TextEditorLiveness& _pLiveness)
{
	CComPtr<IRawElementProviderSimple> pProvider;
	pProvider.Attach(make_provider(_pLiveness));
	return(::UiaReturnRawElementProvider(_hWnd, _wParam, _lParam, pProvider));
}

void RaiseTextEditorEvent(const TextEditorLiveness& _pLiveness, int _nEventId)
{
	CComPtr<IRawElementProviderSimple> pProvider;
	pProvider.Attach(make_provider(_pLiveness));
	::UiaRaiseAutomationEvent(pProvider, _nEventId);
}
