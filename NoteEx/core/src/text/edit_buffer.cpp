#include "pynote/core/text/edit_buffer.h"

#include <algorithm>
#include <utility>

namespace
{
	enum class E_CHAR_CLASS { Newline, Space, Separator, Other };

	E_CHAR_CLASS class_of(char16_t _cUnit) noexcept
	{
		switch (_cUnit)
		{
		case u'\n':
			return(E_CHAR_CLASS::Newline);
		case u' ':
		case u'\t':
		case u'\u00A0':
		case u'\u3000':
		case u'\u2028':
			return(E_CHAR_CLASS::Space);
		default:
			break;
		}

		// '_' 를 뺀 ASCII 문장부호.
		const bool bAlnum = (_cUnit >= u'0' && _cUnit <= u'9') || (_cUnit >= u'A' && _cUnit <= u'Z')
			|| (_cUnit >= u'a' && _cUnit <= u'z');
		if (_cUnit > 0x20 && _cUnit < 0x7F && _cUnit != u'_' && !bAlnum)
		{
			return(E_CHAR_CLASS::Separator);
		}
		return(E_CHAR_CLASS::Other);
	}

	bool is_high_surrogate(char16_t _cUnit) noexcept { return(_cUnit >= 0xD800 && _cUnit <= 0xDBFF); }
	bool is_low_surrogate(char16_t _cUnit) noexcept { return(_cUnit >= 0xDC00 && _cUnit <= 0xDFFF); }

	bool splits_pair(std::u16string_view _sText, std::size_t _nPosition) noexcept
	{
		return(_nPosition > 0 && _nPosition < _sText.size()
			&& is_low_surrogate(_sText[_nPosition]) && is_high_surrogate(_sText[_nPosition - 1]));
	}

	// CRLF, CR, U+2029 를 '\n' 하나로 만들고 짝 없는 서로게이트를 버린다.
	// U+2028 을 포함한 나머지 단위는 그대로 둔다.
	std::u16string normalise(std::u16string_view _sText, bool _bDropBom)
	{
		if (_bDropBom && !_sText.empty() && _sText.front() == u'\uFEFF')
		{
			_sText.remove_prefix(1);
		}

		std::u16string sResult;
		sResult.reserve(_sText.size());
		for (std::size_t i = 0; i < _sText.size(); ++i)
		{
			char16_t cUnit = _sText[i];
			if (cUnit == u'\r')
			{
				if (i + 1 < _sText.size() && _sText[i + 1] == u'\n') { ++i; }
				cUnit = u'\n';
			}
			else if (cUnit == u'\u2029')
			{
				cUnit = u'\n';
			}
			else if (is_low_surrogate(cUnit))
			{
				continue;
			}
			else if (is_high_surrogate(cUnit))
			{
				if (i + 1 >= _sText.size() || !is_low_surrogate(_sText[i + 1])) { continue; }
				sResult.push_back(cUnit);
				cUnit = _sText[++i];
			}
			sResult.push_back(cUnit);
		}
		return(sResult);
	}
}

namespace pynote::core::text
{
	void C_EDIT_BUFFER::Load(std::u16string_view _sText)
	{
		// 인자가 본문 자신을 가리킬 수 있으므로 새 문자열을 만든 뒤에 바꾼다.
		std::u16string sText = normalise(_sText, true);
		this->m_sText = std::move(sText);

		this->m_ParagraphStarts.assign(1, 0);
		for (std::size_t i = 0; i < this->m_sText.size(); ++i)
		{
			if (this->m_sText[i] == u'\n') { this->m_ParagraphStarts.push_back(i + 1); }
		}

		this->m_UndoSteps.clear();
		this->m_RedoSteps.clear();
		this->m_nAnchor = 0;
		this->m_nCursor = 0;
		this->m_nGroupDepth = 0;
		this->m_bGroupStepOpen = false;
	}

	std::u16string C_EDIT_BUFFER::PlainText() const
	{
		return(this->PlainText(S_TEXT_RANGE{ 0, this->m_sText.size() }));
	}

	std::u16string C_EDIT_BUFFER::PlainText(S_TEXT_RANGE _Range) const
	{
		const std::size_t nFirst = std::min(_Range.nStart, this->m_sText.size());
		const std::size_t nLast = std::min(_Range.nEnd, this->m_sText.size());
		const std::size_t nStart = std::min(nFirst, nLast);

		std::u16string sResult = this->m_sText.substr(nStart, std::max(nFirst, nLast) - nStart);
		for (char16_t& cUnit : sResult)
		{
			if (cUnit == u'\u2028' || cUnit == u'\uFDD0' || cUnit == u'\uFDD1') { cUnit = u'\n'; }
			else if (cUnit == u'\u00A0') { cUnit = u' '; }
		}
		return(sResult);
	}

	std::u16string_view C_EDIT_BUFFER::Raw() const noexcept
	{
		return(this->m_sText);
	}

	std::size_t C_EDIT_BUFFER::Length() const noexcept
	{
		return(this->m_sText.size());
	}

	std::size_t C_EDIT_BUFFER::ParagraphCount() const noexcept
	{
		return(this->m_ParagraphStarts.size());
	}

	std::size_t C_EDIT_BUFFER::ParagraphStart(std::size_t _nParagraph) const
	{
		return(this->m_ParagraphStarts[std::min(_nParagraph, this->m_ParagraphStarts.size() - 1)]);
	}

	std::size_t C_EDIT_BUFFER::ParagraphLength(std::size_t _nParagraph) const
	{
		const std::size_t nParagraph = std::min(_nParagraph, this->m_ParagraphStarts.size() - 1);
		const std::size_t nEnd = (nParagraph + 1 < this->m_ParagraphStarts.size())
			? this->m_ParagraphStarts[nParagraph + 1] - 1
			: this->m_sText.size();
		return(nEnd - this->m_ParagraphStarts[nParagraph]);
	}

	std::size_t C_EDIT_BUFFER::ParagraphAt(std::size_t _nPosition) const
	{
		const std::size_t nPosition = std::min(_nPosition, this->m_sText.size());
		const auto itNext = std::upper_bound(this->m_ParagraphStarts.begin(), this->m_ParagraphStarts.end(), nPosition);
		return(static_cast<std::size_t>(itNext - this->m_ParagraphStarts.begin()) - 1);
	}

	std::size_t C_EDIT_BUFFER::Anchor() const noexcept
	{
		return(this->m_nAnchor);
	}

	std::size_t C_EDIT_BUFFER::Cursor() const noexcept
	{
		return(this->m_nCursor);
	}

	S_TEXT_RANGE C_EDIT_BUFFER::Selection() const noexcept
	{
		return(S_TEXT_RANGE{ std::min(this->m_nAnchor, this->m_nCursor), std::max(this->m_nAnchor, this->m_nCursor) });
	}

	bool C_EDIT_BUFFER::HasSelection() const noexcept
	{
		return(this->m_nAnchor != this->m_nCursor);
	}

	void C_EDIT_BUFFER::SetSelection(std::size_t _nAnchor, std::size_t _nCursor) noexcept
	{
		const auto snap = [this](std::size_t _nPosition) noexcept
		{
			const std::size_t nPosition = std::min(_nPosition, this->m_sText.size());
			return(splits_pair(this->m_sText, nPosition) ? nPosition - 1 : nPosition);
		};
		this->m_nAnchor = snap(_nAnchor);
		this->m_nCursor = snap(_nCursor);
	}

	bool C_EDIT_BUFFER::Insert(std::u16string_view _sText, E_EDIT_GROUPING _eGrouping,
		std::vector<S_EDIT_DELTA>* _pDeltas)
	{
		// 선택을 지우기 전에 복사한다 - 인자가 본문 자신을 가리킬 수 있다.
		std::u16string sText = normalise(_sText, _eGrouping == E_EDIT_GROUPING::Block);
		const bool bSelection = this->HasSelection();
		if (sText.empty() && !bSelection) { return(false); }

		if (bSelection)
		{
			this->BeginGroup();
			this->Erase(this->Selection(), E_EDIT_GROUPING::Block, _pDeltas);
		}

		if (!sText.empty())
		{
			const std::size_t nPosition = this->m_nCursor;
			this->Replace(nPosition, 0, sText, _pDeltas);
			this->m_nInsertedUnits += sText.size();
			this->m_nCursor = nPosition + sText.size();
			this->m_nAnchor = this->m_nCursor;
			this->Record(S_COMMAND{ true, _eGrouping, nPosition, std::move(sText), this->m_nInsertedUnits });
		}

		if (bSelection) { this->EndGroup(); }
		return(true);
	}

	bool C_EDIT_BUFFER::Erase(S_TEXT_RANGE _Range, E_EDIT_GROUPING _eGrouping, std::vector<S_EDIT_DELTA>* _pDeltas)
	{
		const std::size_t nFirst = std::min(_Range.nStart, this->m_sText.size());
		const std::size_t nLast = std::min(_Range.nEnd, this->m_sText.size());
		std::size_t nStart = std::min(nFirst, nLast);
		std::size_t nEnd = std::max(nFirst, nLast);
		if (nStart == nEnd) { return(false); }
		// 빈 범위 판정 뒤에 넓힌다 - 짝 가운데의 빈 범위는 지울 것이 없다.
		if (splits_pair(this->m_sText, nStart)) { --nStart; }
		if (splits_pair(this->m_sText, nEnd)) { ++nEnd; }
		const std::size_t nLength = nEnd - nStart;

		std::u16string sRemoved = this->m_sText.substr(nStart, nLength);
		this->Replace(nStart, nLength, {}, _pDeltas);
		this->m_nCursor = nStart;
		this->m_nAnchor = nStart;
		this->Record(S_COMMAND{ false, _eGrouping, nStart, std::move(sRemoved), 0 });
		return(true);
	}

	void C_EDIT_BUFFER::BeginGroup(std::optional<std::size_t> _EditCursor)
	{
		if (this->m_nGroupDepth == 0) { this->m_EditCursor = _EditCursor; }
		++this->m_nGroupDepth;
	}

	void C_EDIT_BUFFER::EndGroup()
	{
		if (this->m_nGroupDepth == 0) { return; }
		if (--this->m_nGroupDepth == 0) { this->m_bGroupStepOpen = false; }
	}

	bool C_EDIT_BUFFER::CanUndo() const noexcept
	{
		return(!this->m_UndoSteps.empty());
	}

	bool C_EDIT_BUFFER::CanRedo() const noexcept
	{
		return(!this->m_RedoSteps.empty());
	}

	bool C_EDIT_BUFFER::Undo(std::vector<S_EDIT_DELTA>* _pDeltas)
	{
		if (this->m_UndoSteps.empty()) { return(false); }

		S_STEP Step = std::move(this->m_UndoSteps.back());
		this->m_UndoSteps.pop_back();
		this->m_bGroupStepOpen = false;

		// 선택은 복원하지 않는다. 커서는 마지막에 적용한 명령이 정한다(묶음이 편집 커서를 남겼으면 그 자리).
		for (auto it = Step.Commands.rbegin(); it != Step.Commands.rend(); ++it)
		{
			if (it->bInsert)
			{
				this->Replace(it->nPosition, it->sText.size(), {}, _pDeltas);
				this->m_nCursor = it->nPosition;
			}
			else
			{
				this->Replace(it->nPosition, 0, it->sText, _pDeltas);
				this->m_nCursor = it->nPosition + it->sText.size();
			}
		}
		if (Step.UndoCursor) { this->m_nCursor = *Step.UndoCursor; }
		this->m_nAnchor = this->m_nCursor;

		this->m_RedoSteps.push_back(std::move(Step));
		return(true);
	}

	bool C_EDIT_BUFFER::Redo(std::vector<S_EDIT_DELTA>* _pDeltas)
	{
		if (this->m_RedoSteps.empty()) { return(false); }

		S_STEP Step = std::move(this->m_RedoSteps.back());
		this->m_RedoSteps.pop_back();
		this->m_bGroupStepOpen = false;

		for (const S_COMMAND& Command : Step.Commands)
		{
			if (Command.bInsert)
			{
				this->Replace(Command.nPosition, 0, Command.sText, _pDeltas);
				this->m_nCursor = Command.nPosition + Command.sText.size();
			}
			else
			{
				this->Replace(Command.nPosition, Command.sText.size(), {}, _pDeltas);
				this->m_nCursor = Command.nPosition;
			}
		}
		this->m_nAnchor = this->m_nCursor;

		this->m_UndoSteps.push_back(std::move(Step));
		return(true);
	}

	S_TEXT_RANGE C_EDIT_BUFFER::BackspaceRange() const noexcept
	{
		if (this->m_nCursor == 0) { return(S_TEXT_RANGE{}); }

		std::size_t nStart = this->m_nCursor - 1;
		if (splits_pair(this->m_sText, nStart)) { --nStart; }
		return(S_TEXT_RANGE{ nStart, this->m_nCursor });
	}

	std::size_t C_EDIT_BUFFER::NextWordStop(std::size_t _nPosition) const
	{
		const std::size_t nSize = this->m_sText.size();
		std::size_t nPosition = std::min(_nPosition, nSize);
		if (nPosition == nSize) { return(nPosition); }

		const E_CHAR_CLASS eClass = class_of(this->m_sText[nPosition]);
		if (eClass == E_CHAR_CLASS::Newline) { return(nPosition + 1); }

		if (eClass != E_CHAR_CLASS::Space)
		{
			while (nPosition < nSize && class_of(this->m_sText[nPosition]) == eClass) { ++nPosition; }
		}
		while (nPosition < nSize && class_of(this->m_sText[nPosition]) == E_CHAR_CLASS::Space) { ++nPosition; }
		return(nPosition);
	}

	std::size_t C_EDIT_BUFFER::PreviousWordStop(std::size_t _nPosition) const
	{
		std::size_t nPosition = std::min(_nPosition, this->m_sText.size());
		if (nPosition == 0) { return(0); }
		if (this->m_sText[nPosition - 1] == u'\n') { return(nPosition - 1); }

		while (nPosition > 0 && class_of(this->m_sText[nPosition - 1]) == E_CHAR_CLASS::Space) { --nPosition; }
		if (nPosition == 0 || this->m_sText[nPosition - 1] == u'\n') { return(nPosition); }

		const E_CHAR_CLASS eClass = class_of(this->m_sText[nPosition - 1]);
		while (nPosition > 0 && class_of(this->m_sText[nPosition - 1]) == eClass) { --nPosition; }
		return(nPosition);
	}

	S_TEXT_RANGE C_EDIT_BUFFER::WordAt(std::size_t _nPosition) const
	{
		std::size_t nPosition = std::min(_nPosition, this->m_sText.size());
		const std::size_t nParagraph = this->ParagraphAt(nPosition);
		const std::size_t nFirst = this->ParagraphStart(nParagraph);
		const std::size_t nLast = nFirst + this->ParagraphLength(nParagraph);
		const auto is_space = [this](std::size_t _nAt)
		{
			return(class_of(this->m_sText[_nAt]) == E_CHAR_CLASS::Space);
		};

		if (nPosition == nLast)
		{
			// 줄 끝은 앞 글자가 일반 글자일 때만 그 낱말이다(구분자·공백 뒤와 빈 문단은 빈 범위).
			if (nLast == nFirst || class_of(this->m_sText[nLast - 1]) != E_CHAR_CLASS::Other)
			{
				return(S_TEXT_RANGE{ nPosition, nPosition });
			}
			nPosition = nLast - 1;
		}
		else if (is_space(nPosition))
		{
			// 공백에서는 같은 문단의 앞 낱말을 고른다. 문단 앞머리 공백은 빈 범위다.
			std::size_t nEnd = nPosition;
			while (nEnd > nFirst && is_space(nEnd - 1)) { --nEnd; }
			if (nEnd == nFirst) { return(S_TEXT_RANGE{ nPosition, nPosition }); }
			nPosition = nEnd - 1;
		}

		const E_CHAR_CLASS eClass = class_of(this->m_sText[nPosition]);
		std::size_t nStart = nPosition;
		while (nStart > nFirst && class_of(this->m_sText[nStart - 1]) == eClass) { --nStart; }
		std::size_t nEnd = nPosition + 1;
		while (nEnd < nLast && class_of(this->m_sText[nEnd]) == eClass) { ++nEnd; }
		return(S_TEXT_RANGE{ nStart, nEnd });
	}

	// _sInserted 는 m_sText 를 가리키면 안 된다.
	void C_EDIT_BUFFER::Replace(std::size_t _nPosition, std::size_t _nRemoved, std::u16string_view _sInserted,
		std::vector<S_EDIT_DELTA>* _pDeltas)
	{
		const std::size_t nFirst = this->ParagraphAt(_nPosition);
		const auto itFirst = this->m_ParagraphStarts.begin() + static_cast<std::ptrdiff_t>(nFirst + 1);
		const auto itLast = std::upper_bound(itFirst, this->m_ParagraphStarts.end(), _nPosition + _nRemoved);
		const std::size_t nRemovedBreaks = static_cast<std::size_t>(itLast - itFirst);

		std::vector<std::size_t> Starts;
		for (std::size_t i = 0; i < _sInserted.size(); ++i)
		{
			if (_sInserted[i] == u'\n') { Starts.push_back(_nPosition + i + 1); }
		}

		for (auto it = itLast; it != this->m_ParagraphStarts.end(); ++it)
		{
			*it = *it - _nRemoved + _sInserted.size();
		}
		const auto itAt = this->m_ParagraphStarts.erase(itFirst, itLast);
		this->m_ParagraphStarts.insert(itAt, Starts.begin(), Starts.end());
		this->m_sText.replace(_nPosition, _nRemoved, _sInserted);

		if (_pDeltas != nullptr)
		{
			_pDeltas->push_back(S_EDIT_DELTA{ _nPosition, _nRemoved, _sInserted.size(),
				nFirst, nRemovedBreaks + 1, Starts.size() + 1 });
		}
	}

	void C_EDIT_BUFFER::Record(S_COMMAND&& _Command)
	{
		this->m_RedoSteps.clear();
		if (this->TryMerge(_Command)) { return; }

		const bool bGroup = (this->m_nGroupDepth > 0);
		if (!bGroup || !this->m_bGroupStepOpen)
		{
			std::optional<std::size_t> UndoCursor;
			if (bGroup && this->m_EditCursor && *this->m_EditCursor != _Command.nPosition) { UndoCursor = this->m_EditCursor; }
			this->m_UndoSteps.push_back(S_STEP{ bGroup, {}, UndoCursor });
			this->m_bGroupStepOpen = bGroup;
		}
		this->m_UndoSteps.back().Commands.push_back(std::move(_Command));
	}

	// 직전 단계의 마지막 명령 하나만 본다.
	bool C_EDIT_BUFFER::TryMerge(const S_COMMAND& _Command)
	{
		if (this->m_nGroupDepth > 0 || this->m_UndoSteps.empty()) { return(false); }

		S_STEP& Step = this->m_UndoSteps.back();
		S_COMMAND& Previous = Step.Commands.back();
		if (Previous.bInsert != _Command.bInsert) { return(false); }
		if (_Command.eGrouping != E_EDIT_GROUPING::Mergeable) { return(false); }
		if (_Command.sText.find(u'\n') != std::u16string::npos) { return(false); }

		if (_Command.bInsert)
		{
			if (_Command.nPosition != Previous.nPosition + Previous.sText.size()) { return(false); }
			if (Previous.sText.back() == u'\n') { return(false); }
			// 그 사이에 다른 삽입이 있었으면(undo 로 되돌렸어도) 합치지 않는다.
			if (Previous.nInsertSerial != _Command.nInsertSerial - _Command.sText.size()) { return(false); }

			Previous.sText += _Command.sText;
			Previous.nInsertSerial = _Command.nInsertSerial;
			return(true);
		}

		// CEILING: Qt 는 제거분이 내부 append 버퍼에서 인접할 것도 요구한다(측정 S38/S39).
		// 이 버퍼는 추적하지 않는다.
		if (Step.bGroup || Previous.eGrouping != E_EDIT_GROUPING::Mergeable) { return(false); }
		if (Previous.sText.find(u'\n') != std::u16string::npos) { return(false); }
		if (_Command.nPosition == Previous.nPosition)
		{
			Previous.sText += _Command.sText;
			return(true);
		}
		if (_Command.nPosition + _Command.sText.size() == Previous.nPosition)
		{
			Previous.sText.insert(0, _Command.sText);
			Previous.nPosition = _Command.nPosition;
			return(true);
		}
		return(false);
	}
}
