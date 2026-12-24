// C_TEXT_EDITOR 의 찾기·바꾸기, 명령 키, 보기 설정, 우클릭 메뉴(W5 S3 [W5-find-view]).
// 원본 대조 정본은 editor/card_editor.py 와 Qt QPlainTextEdit 의 표준 동작이다.

#include "CTextEditor.h"

#include <windowsx.h>
#include <icu.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace
{
	using pynote::core::text::E_EDIT_GROUPING;
	using pynote::core::text::S_EDIT_DELTA;
	using pynote::core::text::S_TEXT_RANGE;

	std::u16string units_of(std::wstring_view _sText)
	{
		return(std::u16string(_sText.begin(), _sText.end()));
	}

	bool is_high(char16_t _cUnit) noexcept { return(_cUnit >= 0xD800 && _cUnit <= 0xDBFF); }
	bool is_low(char16_t _cUnit) noexcept { return(_cUnit >= 0xDC00 && _cUnit <= 0xDFFF); }

	// 코드포인트 단순 접기의 _nAt 자리 UTF-16 단위다. 단순 접기는 길이를 바꾸지 않아 위치가 그대로다.
	char16_t folded_unit(std::u16string_view _sText, std::size_t _nAt) noexcept
	{
		const char16_t cUnit = _sText[_nAt];
		if (cUnit < 0x80) { return(cUnit >= u'A' && cUnit <= u'Z' ? static_cast<char16_t>(cUnit + 32) : cUnit); }
		if (!is_high(cUnit) && !is_low(cUnit))
		{
			return(static_cast<char16_t>(::u_foldCase(cUnit, U_FOLD_CASE_DEFAULT)));
		}
		const std::size_t nHigh = is_high(cUnit) ? _nAt : _nAt - 1;
		if ((is_low(cUnit) && _nAt == 0) || nHigh + 1 >= _sText.size()
			|| !is_high(_sText[nHigh]) || !is_low(_sText[nHigh + 1])) { return(cUnit); }
		const UChar32 cPoint = ::u_foldCase(0x10000 + ((static_cast<UChar32>(_sText[nHigh]) - 0xD800) << 10)
			+ (static_cast<UChar32>(_sText[nHigh + 1]) - 0xDC00), U_FOLD_CASE_DEFAULT);
		if (cPoint < 0x10000) { return(cUnit); }
		return(is_high(cUnit) ? static_cast<char16_t>(0xD800 + ((cPoint - 0x10000) >> 10))
			: static_cast<char16_t>(0xDC00 + ((cPoint - 0x10000) & 0x3FF)));
	}

	// 원본 QTextDocument.find 의 비교다: 문단 글의 U+00A0 은 공백으로 보고(찾을 말은 그대로),
	// 일치는 문단을 넘지 않는다. 본문은 복사하지 않는다.
	class C_SEARCH
	{
	public:
		C_SEARCH(std::u16string_view _sText, std::u16string_view _sNeedle, bool _bCaseSensitive)
			: m_sText(_sText), m_sNeedle(_sNeedle), m_bCaseSensitive(_bCaseSensitive)
		{
			if (!_bCaseSensitive)
			{
				for (std::size_t i = 0; i < _sNeedle.size(); ++i) { m_sNeedle[i] = folded_unit(_sNeedle, i); }
			}
			// 줄바꿈이 든 말은 어디에도 없다.
			if (m_sNeedle.find(u'\n') != std::u16string::npos) { m_sNeedle.clear(); }
		}

		std::optional<std::size_t> Forward(std::size_t _nFrom) const noexcept
		{
			if (m_sNeedle.empty()) { return(std::nullopt); }
			for (std::size_t i = _nFrom; i + m_sNeedle.size() <= m_sText.size(); ++i)
			{
				if (this->matches_(i)) { return(i); }
			}
			return(std::nullopt);
		}

		// _nLast 이하에서 시작하는 마지막 일치다.
		std::optional<std::size_t> Backward(std::size_t _nLast) const noexcept
		{
			if (m_sNeedle.empty() || m_sText.size() < m_sNeedle.size()) { return(std::nullopt); }
			for (std::size_t i = (std::min)(_nLast, m_sText.size() - m_sNeedle.size()); ; --i)
			{
				if (this->matches_(i)) { return(i); }
				if (i == 0) { return(std::nullopt); }
			}
		}

	private:
		bool matches_(std::size_t _nAt) const noexcept
		{
			for (std::size_t k = 0; k < m_sNeedle.size(); ++k)
			{
				const std::size_t i = _nAt + k;
				char16_t cUnit = m_sText[i];
				if (cUnit == u'\u00A0') { cUnit = u' '; }
				else if (!m_bCaseSensitive) { cUnit = folded_unit(m_sText, i); }
				if (cUnit != m_sNeedle[k]) { return(false); }
			}
			return(true);
		}

		std::u16string_view m_sText;
		std::u16string m_sNeedle;
		bool m_bCaseSensitive;
	};

	// 파이썬 str.casefold()(전체 접기)다. 바꾸기의 선택 비교만 쓴다.
	// CEILING: ICU 의 유니코드 판이 파이썬과 다르면 새로 정해진 글자에서 갈릴 수 있다.
	std::u16string full_fold(std::u16string_view _sText)
	{
		std::u16string sResult(_sText.size() * 3 + 1, u'\0');
		UErrorCode eStatus = U_ZERO_ERROR;
		const int32_t nLength = ::u_strFoldCase(reinterpret_cast<UChar*>(sResult.data()),
			static_cast<int32_t>(sResult.size()), reinterpret_cast<const UChar*>(_sText.data()),
			static_cast<int32_t>(_sText.size()), U_FOLD_CASE_DEFAULT, &eStatus);
		if (U_FAILURE(eStatus)) { return(std::u16string(_sText)); }
		sResult.resize(static_cast<std::size_t>(nLength));
		return(sResult);
	}

	// 원본 canPaste: 붙여 넣을 글이 비어 있으면 메뉴의 붙여넣기는 흐리다.
	bool clipboard_has_text(HWND _hOwner)
	{
		if (!::IsClipboardFormatAvailable(CF_UNICODETEXT) || !::OpenClipboard(_hOwner)) { return(false); }
		bool bText = false;
		if (const HANDLE hData = ::GetClipboardData(CF_UNICODETEXT))
		{
			if (const wchar_t* pText = static_cast<const wchar_t*>(::GlobalLock(hData)))
			{
				bText = *pText != L'\0';
				::GlobalUnlock(hData);
			}
		}
		::CloseClipboard();
		return(bText);
	}
}

void C_TEXT_EDITOR::SetFindHandler(EditorFindHandler _Handler)
{
	m_FindHandler = std::move(_Handler);
}

void C_TEXT_EDITOR::SetContextMenuExecutor(EditorMenuExecutor _Executor)
{
	m_MenuExecutor = std::move(_Executor);
}

bool C_TEXT_EDITOR::FindText(const std::wstring& _sText, bool _bBackwards, bool _bCaseSensitive)
{
	if (_sText.empty()) { return(false); }
	if (this->IsComposing()) { this->complete_composition_(); }
	const std::u16string sNeedle = units_of(_sText);
	const auto try_find = [&]()
	{
		const S_TEXT_RANGE Selection = m_Buffer.Selection();
		const C_SEARCH Search(m_Buffer.Raw(), sNeedle, _bCaseSensitive);
		std::optional<std::size_t> nFound;
		if (!_bBackwards) { nFound = Search.Forward(Selection.nEnd); }
		else if (Selection.nStart > 0) { nFound = Search.Backward(Selection.nStart - 1); }
		if (!nFound) { return(false); }
		this->select_(*nFound, *nFound + sNeedle.size(), false);
		return(true);
	};
	if (try_find()) { return(true); }
	// 원본은 커서를 문서 끝(뒤로)·처음(앞으로)으로 옮긴 뒤 다시 찾는다. 없어도 커서는 거기 남는다.
	const std::size_t nEdge = _bBackwards ? m_Buffer.Length() : 0;
	this->select_(nEdge, nEdge, false);
	return(try_find());
}

bool C_TEXT_EDITOR::ReplaceOne(const std::wstring& _sFind, const std::wstring& _sReplacement, bool _bCaseSensitive)
{
	if (_sFind.empty()) { return(false); }
	if (this->IsComposing()) { this->complete_composition_(); }
	const std::u16string sFind = units_of(_sFind);
	const S_TEXT_RANGE Selection = m_Buffer.Selection();
	const std::size_t nSelected = Selection.nEnd - Selection.nStart;
	bool bMatches = false;
	// 접기는 길이를 세 배까지만 늘린다. 그보다 긴 선택은 볼 것도 없다.
	if (nSelected <= sFind.size() * 3)
	{
		// 원본 selectedText() 는 문단 구분을 U+2029 로 준다 - 줄바꿈이 든 찾을 말과는 같지 않다.
		std::u16string sSelected(m_Buffer.Raw().substr(Selection.nStart, nSelected));
		std::replace(sSelected.begin(), sSelected.end(), u'\n', u'\u2029');
		bMatches = _bCaseSensitive ? sSelected == sFind : full_fold(sSelected) == full_fold(sFind);
	}
	if (!bMatches && !this->FindText(_sFind, false, _bCaseSensitive)) { return(false); }
	std::vector<S_EDIT_DELTA> Deltas;
	if (!m_Buffer.Insert(units_of(_sReplacement), E_EDIT_GROUPING::Block, &Deltas)) { return(false); }
	// 원본 textCursor().insertText 는 화면을 옮기지 않는다.
	this->apply_change_(Deltas, E_TEXT_INPUT_SOURCE::None, false);
	return(true);
}

std::size_t C_TEXT_EDITOR::ReplaceAll(const std::wstring& _sFind, const std::wstring& _sReplacement,
	bool _bCaseSensitive)
{
	if (_sFind.empty()) { return(0); }
	if (this->IsComposing()) { this->complete_composition_(); }
	const std::u16string sNeedle = units_of(_sFind);
	const std::size_t nNeedle = sNeedle.size();
	std::vector<std::size_t> Matches;
	{
		const C_SEARCH Search(m_Buffer.Raw(), sNeedle, _bCaseSensitive);
		for (auto nAt = Search.Forward(0); nAt; nAt = Search.Forward(*nAt + nNeedle)) { Matches.push_back(*nAt); }
	}
	if (Matches.empty()) { return(0); }

	const std::size_t nAnchor = m_Buffer.Anchor();
	const std::size_t nCursor = m_Buffer.Cursor();
	std::vector<S_EDIT_DELTA> Deltas;
	const auto replace = [this, &Deltas](std::size_t _nStart, std::size_t _nEnd, std::u16string_view _sWith)
	{
		const std::size_t nBefore = Deltas.size();
		m_Buffer.SetSelection(_nStart, _nEnd);
		m_Buffer.Insert(_sWith, E_EDIT_GROUPING::Block, &Deltas);
		// 지우기와 넣기 두 조각을 하나로 잇는다. 둘로 두면 문단 배치가 지운 구간의 첫 문단으로
		// 접혀 보던 자리를 잃는다(원본은 화면을 두고 바꾼다).
		if (Deltas.size() == nBefore + 2)
		{
			Deltas[nBefore].nInserted = Deltas[nBefore + 1].nInserted;
			Deltas[nBefore].nInsertedParagraphs = Deltas[nBefore + 1].nInsertedParagraphs;
			Deltas.pop_back();
		}
	};
	// 첫 일치·가운데·끝 일치 세 토막으로 한 단계를 만든다. 일치마다 고치면 본문 길이 x 개수가
	// 들고, 첫·끝 명령을 따로 두면 undo·redo 커서와 뒤이은 타자의 병합이 원본과 같다.
	const std::u16string sReplacement = units_of(_sReplacement);
	// 첫 토막이 맡는 일치 수. 원본(Qt)은 넣는 글이 없으면 맞붙은 일치의 지우기를 한 명령으로 합쳐
	// undo 커서가 그 끝에 선다.
	std::size_t nHead = 1;
	if (sReplacement.empty() || sReplacement == u"\uFEFF")
	{
		while (nHead < Matches.size() && Matches[nHead] == Matches[nHead - 1] + nNeedle) { ++nHead; }
	}
	// Insert 는 앞의 U+FEFF 하나를 버린다(원본 insertText 도 같다). 이미 들어간 글에서 모은 토막은
	// 하나를 덧대 지킨다.
	const auto keep_bom = [](std::u16string _sText)
	{
		if (!_sText.empty() && _sText.front() == u'\uFEFF') { _sText.insert(0, 1, u'\uFEFF'); }
		return(_sText);
	};
	// 원본은 새 커서(0)에서 편집 묶음을 연다: 첫 일치가 0 이 아니면 undo 커서는 0 이다.
	m_Buffer.BeginGroup(std::size_t{ 0 });
	replace(Matches.front(), Matches.front() + nHead * nNeedle, sReplacement);
	// 버퍼가 줄바꿈을 정리하므로 실제로 들어간 길이는 커서로 잰다.
	const std::size_t nWith = m_Buffer.Cursor() - Matches.front();
	const std::u16string sWith(m_Buffer.Raw().substr(Matches.front(), nWith));
	// _nIndex 번째 일치의 지금 위치다(앞의 _nIndex 개가 이미 바뀐 뒤).
	const auto shifted = [&](std::size_t _nIndex) { return(Matches[_nIndex] + _nIndex * nWith - _nIndex * nNeedle); };
	if (Matches.size() > nHead + 1)
	{
		const std::size_t nLast = Matches.size() - 2;
		// 첫 토막만 바뀐 지금, 뒤 일치의 끝 위치다.
		const auto end_of = [&](std::size_t _nIndex)
		{
			return(Matches[_nIndex] + nNeedle + nHead * nWith - nHead * nNeedle);
		};
		std::u16string sSpan;
		for (std::size_t i = nHead; i <= nLast; ++i)
		{
			if (i > nHead)
			{
				const std::size_t nGap = Matches[i] - (Matches[i - 1] + nNeedle);
				sSpan.append(m_Buffer.Raw().substr(end_of(i - 1), nGap));
			}
			sSpan.append(sWith);
		}
		replace(shifted(nHead), end_of(nLast), keep_bom(std::move(sSpan)));
	}
	if (Matches.size() > nHead)
	{
		const std::size_t nAt = shifted(Matches.size() - 1);
		replace(nAt, nAt + nNeedle, keep_bom(sWith));
	}
	m_Buffer.EndGroup();

	// 원본은 별도 커서로 고치므로 편집면의 커서는 문서를 따라간다: 바뀐 구간의 처음부터 끝까지에
	// 있던 위치는 새 글 뒤로, 그 뒤의 위치는 길이 차이만큼 옮긴다.
	const auto moved = [&](std::size_t _nPosition)
	{
		std::size_t nAt = _nPosition;
		for (std::size_t i = 0; i < Matches.size(); ++i)
		{
			const std::size_t nStart = shifted(i);
			if (nAt < nStart) { break; }
			nAt = nAt <= nStart + nNeedle ? nStart + nWith : nAt + nWith - nNeedle;
		}
		return(nAt);
	};
	const std::size_t nMovedAnchor = moved(nAnchor);
	m_Buffer.SetSelection(nMovedAnchor, moved(nCursor));
	this->apply_change_(Deltas, E_TEXT_INPUT_SOURCE::None, false);
	return(Matches.size());
}

bool C_TEXT_EDITOR::CollapseSelection()
{
	if (!m_Buffer.HasSelection()) { return(false); }
	this->select_(m_Buffer.Cursor(), m_Buffer.Cursor(), false);
	return(true);
}

bool C_TEXT_EDITOR::HandleCommandKey(UINT _nKey, bool _bControl, bool _bShift, bool _bAlt)
{
	// Ctrl+Alt 는 AltGr 글자 입력이다(handle_key_ 와 같다).
	if (_bAlt) { return(false); }
	if (_nKey == VK_ESCAPE) { return(this->CollapseSelection()); }
	const auto request = [this](E_EDITOR_FIND_COMMAND _eCommand)
	{
		if (!m_FindHandler) { return(false); }
		const EditorFindHandler Handler = m_FindHandler;
		Handler(_eCommand);
		return(true);
	};
	// 원본은 F3 을 수식키 없음과 Shift 만 받고, Ctrl 조합은 Ctrl 비트만 본다.
	if (_nKey == VK_F3)
	{
		return(!_bControl && request(_bShift ? E_EDITOR_FIND_COMMAND::Previous : E_EDITOR_FIND_COMMAND::Next));
	}
	if (!_bControl) { return(false); }
	switch (_nKey)
	{
	case L'F': return(request(E_EDITOR_FIND_COMMAND::Find));
	case L'H': return(request(E_EDITOR_FIND_COMMAND::Replace));
	case VK_OEM_PLUS:
	case VK_ADD:
		this->Zoom(1);
		return(true);
	case VK_OEM_MINUS:
		// Shift+- 는 원본에서 밑줄 키라 확대 키가 아니다.
		if (_bShift) { return(false); }
		this->Zoom(-1);
		return(true);
	case VK_SUBTRACT:
		this->Zoom(-1);
		return(true);
	case L'0':
		if (_bShift) { return(false); }
		this->ResetZoom();
		return(true);
	case VK_NUMPAD0:
		this->ResetZoom();
		return(true);
	default:
		return(false);
	}
}

void C_TEXT_EDITOR::SetEditorFont(const std::wstring& _sFamily, int _nPointSize)
{
	const std::wstring sFamily = _sFamily.empty() ? m_sFontFamily : _sFamily;
	const int nPointSize = _nPointSize > 0 ? _nPointSize : m_nFontPointSize;
	m_nBasePointSize = nPointSize;
	this->apply_font_(sFamily, nPointSize);
}

bool C_TEXT_EDITOR::SetLineSpacing(double _dMultiplier)
{
	if (!(_dMultiplier > 0.0) || !std::isfinite(_dMultiplier)) { return(false); }
	const float fSpacing = static_cast<float>(_dMultiplier);
	if (fSpacing == m_fLineSpacing) { return(true); }
	m_fLineSpacing = fSpacing;
	this->view_changed_(false);
	return(true);
}

void C_TEXT_EDITOR::Zoom(int _nSteps)
{
	// 원본 zoomOut 은 1pt 에서 멈춘다.
	const int nPointSize = m_nFontPointSize + _nSteps;
	if (nPointSize > 0) { this->apply_font_(m_sFontFamily, nPointSize); }
}

void C_TEXT_EDITOR::ResetZoom()
{
	this->apply_font_(m_sFontFamily, m_nBasePointSize);
}

void C_TEXT_EDITOR::SetWrap(bool _bWrap)
{
	if (_bWrap == m_bWrap) { return; }
	m_bWrap = _bWrap;
	m_fScrollX = 0.0f;
	// 원본 setLineWrapMode 는 커서를 보이게 한다.
	this->view_changed_(true);
}

bool C_TEXT_EDITOR::Wrap() const noexcept
{
	return(m_bWrap);
}

int C_TEXT_EDITOR::FontPointSize() const noexcept
{
	return(m_nFontPointSize);
}

const std::wstring& C_TEXT_EDITOR::FontFamily() const noexcept
{
	return(m_sFontFamily);
}

float C_TEXT_EDITOR::HorizontalOffsetDip() const noexcept
{
	return(m_fScrollX);
}

void C_TEXT_EDITOR::apply_font_(const std::wstring& _sFamily, int _nPointSize)
{
	if (_sFamily == m_sFontFamily && _nPointSize == m_nFontPointSize) { return; }
	m_sFontFamily = _sFamily;
	m_nFontPointSize = _nPointSize;
	m_fFontSizeDip = static_cast<float>(_nPointSize) * 96.0f / 72.0f;
	this->view_changed_(false);
}

void C_TEXT_EDITOR::view_changed_(bool _bScrollToCaret)
{
	m_fLineHeightDip = 0.0f;
	m_PreferredX.reset();
	this->reset_layouts_();
	if (!this->m_hWnd) { return; }
	if (m_bFocused)
	{
		::DestroyCaret();
		::CreateCaret(this->m_hWnd, nullptr, 1, this->dip_to_px_(this->line_height_()));
	}
	this->refresh_view_(_bScrollToCaret);
}

LRESULT C_TEXT_EDITOR::OnContextMenu(UINT, WPARAM, LPARAM _lParam, BOOL& _bHandled)
{
	POINT Screen{ GET_X_LPARAM(_lParam), GET_Y_LPARAM(_lParam) };
	if (_lParam == -1)
	{
		// 키보드(Shift+F10·메뉴 키)는 커서 자리에 띄운다.
		POINT Caret{};
		if (!this->PointFromPosition(m_Buffer.Cursor(), &Caret)) { Caret = POINT{ 0, 0 }; }
		::ClientToScreen(this->m_hWnd, &Caret);
		Screen = Caret;
	}
	else
	{
		POINT Client = Screen;
		::ScreenToClient(this->m_hWnd, &Client);
		RECT Area{};
		this->GetClientRect(&Area);
		// 스크롤 막대의 메뉴는 시스템 몫이다.
		if (!::PtInRect(&Area, Client))
		{
			_bHandled = FALSE;
			return(0);
		}
	}
	if (!m_MenuExecutor) { return(0); }
	if (this->IsComposing()) { this->complete_composition_(); }
	if (::GetFocus() != this->m_hWnd) { ::SetFocus(this->m_hWnd); }

	const HMENU hMenu = ::CreatePopupMenu();
	if (!hMenu) { return(0); }
	const bool bSelection = m_Buffer.HasSelection();
	const auto add = [hMenu](UINT _nId, const wchar_t* _pText, bool _bEnabled)
	{
		::AppendMenuW(hMenu, MF_STRING | (_bEnabled ? MF_ENABLED : MF_GRAYED), _nId, _pText);
	};
	// 항목·순서·글·활성 상태는 원본이 쓰는 Qt 표준 메뉴다(번역기를 올리지 않아 영문이다).
	add(EDITOR_MENU_UNDO, L"&Undo\tCtrl+Z", m_Buffer.CanUndo());
	add(EDITOR_MENU_REDO, L"&Redo\tCtrl+Y", m_Buffer.CanRedo());
	::AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
	add(EDITOR_MENU_CUT, L"Cu&t\tCtrl+X", bSelection);
	add(EDITOR_MENU_COPY, L"&Copy\tCtrl+C", bSelection);
	add(EDITOR_MENU_PASTE, L"&Paste\tCtrl+V", clipboard_has_text(this->m_hWnd));
	add(EDITOR_MENU_DELETE, L"Delete", bSelection);
	::AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
	add(EDITOR_MENU_SELECT_ALL, L"Select All\tCtrl+A", m_Buffer.Length() > 0);

	const HWND hWnd = this->m_hWnd;
	const EditorMenuExecutor Executor = m_MenuExecutor;
	const UINT nCommand = Executor(hMenu, Screen);
	::DestroyMenu(hMenu);
	// 메뉴의 모달 루프 동안 창이 닫혔을 수 있다.
	if (!::IsWindow(hWnd)) { return(0); }
	switch (nCommand)
	{
	case EDITOR_MENU_UNDO: this->Undo(); break;
	case EDITOR_MENU_REDO: this->Redo(); break;
	case EDITOR_MENU_CUT: this->Cut(); break;
	case EDITOR_MENU_COPY: this->Copy(); break;
	case EDITOR_MENU_PASTE: this->Paste(); break;
	case EDITOR_MENU_DELETE: this->erase_(m_Buffer.Selection(), E_EDIT_GROUPING::Block); break;
	case EDITOR_MENU_SELECT_ALL: this->SelectAll(); break;
	default: break;
	}
	return(0);
}
