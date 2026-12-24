#include <catch_amalgamated.hpp>

#include "pynote/core/text/edit_buffer.h"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <optional>
#include <random>
#include <string>
#include <vector>

#pragma comment(lib, "NoteExCore")

namespace
{
	using pynote::core::text::C_EDIT_BUFFER;
	using pynote::core::text::E_EDIT_GROUPING;
	using pynote::core::text::S_EDIT_DELTA;
	using pynote::core::text::S_TEXT_RANGE;

	// Catch2 가 char16_t 문자열을 읽을 수 있게 출력하지 못해 ASCII 로 바꿔 비교한다.
	std::string dump(std::u16string_view _sText)
	{
		std::string sResult;
		for (const char16_t cUnit : _sText)
		{
			if (cUnit >= 0x20 && cUnit < 0x7F && cUnit != u'\\')
			{
				sResult.push_back(static_cast<char>(cUnit));
				continue;
			}
			char aEscape[8]{};
			std::snprintf(aEscape, sizeof(aEscape), "\\u%04X", static_cast<unsigned>(cUnit));
			sResult += aEscape;
		}
		return(sResult);
	}

	std::string state(const C_EDIT_BUFFER& _Buffer)
	{
		std::string sResult = dump(_Buffer.PlainText()) + "@" + std::to_string(_Buffer.Cursor());
		if (_Buffer.Anchor() != _Buffer.Cursor()) { sResult += " anchor=" + std::to_string(_Buffer.Anchor()); }
		return(sResult);
	}

	bool is_high_surrogate(char16_t _cUnit)
	{
		return(_cUnit >= 0xD800 && _cUnit <= 0xDBFF);
	}

	bool is_low_surrogate(char16_t _cUnit)
	{
		return(_cUnit >= 0xDC00 && _cUnit <= 0xDFFF);
	}

	// ---- 측정 행의 조작 -------------------------------------------------------------------

	using Action = std::function<void(C_EDIT_BUFFER&)>;

	// 키 입력: 글자(서로게이트 쌍 포함) 하나가 Mergeable 삽입 하나다. Enter 도 같다.
	Action type(std::u16string _sText)
	{
		return([_sText](C_EDIT_BUFFER& _Buffer)
		{
			for (std::size_t i = 0; i < _sText.size();)
			{
				const std::size_t nUnits = (is_high_surrogate(_sText[i]) && i + 1 < _sText.size()) ? 2 : 1;
				_Buffer.Insert(std::u16string_view(_sText).substr(i, nUnits), E_EDIT_GROUPING::Mergeable, nullptr);
				i += nUnits;
			}
		});
	}

	// 붙여넣기와 IME 확정.
	Action paste(std::u16string _sText)
	{
		return([_sText](C_EDIT_BUFFER& _Buffer) { _Buffer.Insert(_sText, E_EDIT_GROUPING::Block, nullptr); });
	}

	// insertPlainText(Ctrl+Enter 포함)와 Shift+Enter.
	Action insert_plain(std::u16string _sText)
	{
		return([_sText](C_EDIT_BUFFER& _Buffer) { _Buffer.Insert(_sText, E_EDIT_GROUPING::Mergeable, nullptr); });
	}

	// 잘라내기와 조합 시작 시의 선택 삭제.
	Action drop_selection()
	{
		return([](C_EDIT_BUFFER& _Buffer) { _Buffer.Erase(_Buffer.Selection(), E_EDIT_GROUPING::Block, nullptr); });
	}

	Action backspace(int _nCount = 1)
	{
		return([_nCount](C_EDIT_BUFFER& _Buffer)
		{
			for (int i = 0; i < _nCount; ++i)
			{
				if (_Buffer.HasSelection()) { _Buffer.Erase(_Buffer.Selection(), E_EDIT_GROUPING::Block, nullptr); }
				else { _Buffer.Erase(_Buffer.BackspaceRange(), E_EDIT_GROUPING::Mergeable, nullptr); }
			}
		});
	}

	// 시험 본문의 Delete 대상은 코드 포인트 하나가 곧 클러스터다.
	Action del(int _nCount = 1)
	{
		return([_nCount](C_EDIT_BUFFER& _Buffer)
		{
			for (int i = 0; i < _nCount; ++i)
			{
				if (_Buffer.HasSelection())
				{
					_Buffer.Erase(_Buffer.Selection(), E_EDIT_GROUPING::Block, nullptr);
					continue;
				}
				const std::size_t nCursor = _Buffer.Cursor();
				const std::size_t nUnits =
					(nCursor < _Buffer.Length() && is_high_surrogate(_Buffer.Raw()[nCursor])) ? 2 : 1;
				_Buffer.Erase({ nCursor, nCursor + nUnits }, E_EDIT_GROUPING::Mergeable, nullptr);
			}
		});
	}

	Action word_backspace(int _nCount)
	{
		return([_nCount](C_EDIT_BUFFER& _Buffer)
		{
			for (int i = 0; i < _nCount; ++i)
			{
				const std::size_t nCursor = _Buffer.Cursor();
				_Buffer.Erase({ _Buffer.PreviousWordStop(nCursor), nCursor }, E_EDIT_GROUPING::Block, nullptr);
			}
		});
	}

	Action word_delete(int _nCount)
	{
		return([_nCount](C_EDIT_BUFFER& _Buffer)
		{
			for (int i = 0; i < _nCount; ++i)
			{
				const std::size_t nCursor = _Buffer.Cursor();
				_Buffer.Erase({ nCursor, _Buffer.NextWordStop(nCursor) }, E_EDIT_GROUPING::Block, nullptr);
			}
		});
	}

	Action move_to(std::size_t _nPosition)
	{
		return([_nPosition](C_EDIT_BUFFER& _Buffer) { _Buffer.SetSelection(_nPosition, _nPosition); });
	}

	Action select(std::size_t _nAnchor, std::size_t _nCursor)
	{
		return([_nAnchor, _nCursor](C_EDIT_BUFFER& _Buffer) { _Buffer.SetSelection(_nAnchor, _nCursor); });
	}

	Action select_all()
	{
		return([](C_EDIT_BUFFER& _Buffer) { _Buffer.SetSelection(0, _Buffer.Length()); });
	}

	Action undo()
	{
		return([](C_EDIT_BUFFER& _Buffer) { _Buffer.Undo(nullptr); });
	}

	Action redo()
	{
		return([](C_EDIT_BUFFER& _Buffer) { _Buffer.Redo(nullptr); });
	}

	Action begin_group()
	{
		return([](C_EDIT_BUFFER& _Buffer) { _Buffer.BeginGroup(); });
	}

	Action end_group()
	{
		return([](C_EDIT_BUFFER& _Buffer) { _Buffer.EndGroup(); });
	}

	struct S_STATE
	{
		std::u16string sText;
		std::size_t nCursor{ 0 };
	};

	std::string expected(const S_STATE& _State)
	{
		return(dump(_State.sText) + "@" + std::to_string(_State.nCursor));
	}

	std::vector<std::string> expected(const std::vector<S_STATE>& _States)
	{
		std::vector<std::string> Result;
		for (const S_STATE& State : _States) { Result.push_back(expected(State)); }
		return(Result);
	}

	struct S_UNDO_CASE
	{
		const char* pId;
		std::u16string sPreset;
		std::size_t nPresetCursor;
		std::vector<Action> Actions;
		S_STATE Final;
		std::vector<S_STATE> Undo;
		std::vector<S_STATE> Redo;	// 비어 있으면 측정 로그에 redo 단계가 없는 행 - 최종 본문만 본다
	};

	// w5_qt_investigation.md M1.2 와 그 탐침(p01, p01b, p01d)의 출력. 눈에 안 보이는 no-op 단계
	// (S03b, S03c)는 뺐고, S38 은 재현하지 않기로 한 차이라 뺐다.
	std::vector<S_UNDO_CASE> undo_cases()
	{
		return(std::vector<S_UNDO_CASE>{
			{ "S01", u"", 0, { type(u"abc def") }, { u"abc def", 7 }, { { u"", 0 } }, { { u"abc def", 7 } } },
			{ "S02", u"", 0, { type(u"abc def ghi") }, { u"abc def ghi", 11 }, { { u"", 0 } }, { { u"abc def ghi", 11 } } },
			{ "S03", u"", 0, { type(u"ab\ncd") }, { u"ab\ncd", 5 },
				{ { u"ab\n", 3 }, { u"ab", 2 }, { u"", 0 } },
				{ { u"ab", 2 }, { u"ab\n", 3 }, { u"ab\ncd", 5 } } },
			{ "S03b", u"", 0, { type(u"ab\n\ncd") }, { u"ab\n\ncd", 6 },
				{ { u"ab\n\n", 4 }, { u"ab\n", 3 }, { u"ab", 2 }, { u"", 0 } },
				{ { u"ab", 2 }, { u"ab\n", 3 }, { u"ab\n\n", 4 }, { u"ab\n\ncd", 6 } } },
			{ "S03c", u"", 0, { type(u"\n\n\n") }, { u"\n\n\n", 3 },
				{ { u"\n\n", 2 }, { u"\n", 1 }, { u"", 0 } },
				{ { u"\n", 1 }, { u"\n\n", 2 }, { u"\n\n\n", 3 } } },
			{ "S04", u"", 0, { type(u"abc"), move_to(2), type(u"X") }, { u"abXc", 3 },
				{ { u"abc", 2 }, { u"", 0 } }, { { u"abc", 3 }, { u"abXc", 3 } } },
			{ "S05", u"", 0, { type(u"abc"), move_to(2), move_to(3), type(u"d") }, { u"abcd", 4 },
				{ { u"", 0 } }, { { u"abcd", 4 } } },
			{ "S05b", u"", 0, { type(u"abc"), move_to(0), move_to(3), type(u"d") }, { u"abcd", 4 },
				{ { u"", 0 } }, { { u"abcd", 4 } } },
			{ "S06", u"", 0, { type(u"abcdef"), backspace(3) }, { u"abc", 3 },
				{ { u"abcdef", 6 }, { u"", 0 } }, { { u"abcdef", 6 }, { u"abc", 3 } } },
			{ "S07", u"abcdef", 0, { del(3) }, { u"def", 0 }, { { u"abcdef", 3 } }, { { u"def", 0 } } },
			{ "S07b", u"abcdef", 6, { backspace(3) }, { u"abc", 3 }, { { u"abcdef", 6 } }, { { u"abc", 3 } } },
			{ "S07c", u"abc def", 7, { backspace(7) }, { u"", 0 }, { { u"abc def", 7 } }, { { u"", 0 } } },
			{ "S07d", u"ab\ncd", 5, { backspace(5) }, { u"", 0 },
				{ { u"ab", 2 }, { u"ab\n", 3 }, { u"ab\ncd", 5 } },
				{ { u"ab\n", 3 }, { u"ab", 2 }, { u"", 0 } } },
			{ "S07e", u"ab\ncd", 0, { del(5) }, { u"", 0 },
				{ { u"cd", 2 }, { u"\ncd", 1 }, { u"ab\ncd", 2 } },
				{ { u"\ncd", 0 }, { u"cd", 0 }, { u"", 0 } } },
			{ "S08", u"", 0, { type(u"abc"), backspace() }, { u"ab", 2 },
				{ { u"abc", 3 }, { u"", 0 } }, { { u"abc", 3 }, { u"ab", 2 } } },
			{ "S09", u"", 0, { type(u"abc"), backspace(), type(u"d") }, { u"abd", 3 },
				{ { u"ab", 2 }, { u"abc", 3 }, { u"", 0 } },
				{ { u"abc", 3 }, { u"ab", 2 }, { u"abd", 3 } } },
			{ "S09b", u"", 0, { type(u"abc"), move_to(2), del() }, { u"ab", 2 },
				{ { u"abc", 3 }, { u"", 0 } }, { { u"abc", 3 }, { u"ab", 2 } } },
			{ "S09c", u"abcdef", 3, { backspace(), del() }, { u"abef", 2 }, { { u"abcdef", 4 } }, { { u"abef", 2 } } },
			{ "S09d", u"abcdef", 3, { del(), backspace() }, { u"abef", 2 }, { { u"abcdef", 4 } }, { { u"abef", 2 } } },
			{ "S09e", u"abcdef", 6, { backspace(), move_to(4), backspace() }, { u"abce", 3 },
				{ { u"abcde", 4 }, { u"abcdef", 6 } }, { { u"abcde", 5 }, { u"abce", 3 } } },
			{ "S10", u"", 0, { type(u"abc"), paste(u"XYZ"), type(u"def") }, { u"abcXYZdef", 9 },
				{ { u"abc", 3 }, { u"", 0 } }, { { u"abc", 3 }, { u"abcXYZdef", 9 } } },
			{ "S10b", u"", 0, { paste(u"XY"), paste(u"ZW") }, { u"XYZW", 4 },
				{ { u"XY", 2 }, { u"", 0 } }, { { u"XY", 2 }, { u"XYZW", 4 } } },
			{ "S10c", u"", 0, { paste(u"a\nb"), type(u"c") }, { u"a\nbc", 4 }, { { u"", 0 } }, { { u"a\nbc", 4 } } },
			{ "S10d", u"", 0, { paste(u"AA"), paste(u"BB") }, { u"AABB", 4 },
				{ { u"AA", 2 }, { u"", 0 } }, { { u"AA", 2 }, { u"AABB", 4 } } },
			{ "S11", u"", 0, { paste(u"한"), paste(u"글"), paste(u"날") }, { u"한글날", 3 },
				{ { u"한글", 2 }, { u"한", 1 }, { u"", 0 } },
				{ { u"한", 1 }, { u"한글", 2 }, { u"한글날", 3 } } },
			{ "S11b", u"", 0, { paste(u"한"), paste(u"글") }, { u"한글", 2 },
				{ { u"한", 1 }, { u"", 0 } }, { { u"한", 1 }, { u"한글", 2 } } },
			{ "S11c", u"", 0, { type(u"ab"), paste(u"한"), type(u"cd") }, { u"ab한cd", 5 },
				{ { u"ab", 2 }, { u"", 0 } }, { { u"ab", 2 }, { u"ab한cd", 5 } } },
			{ "S11d", u"", 0, { paste(u"한글"), paste(u"날") }, { u"한글날", 3 },
				{ { u"한글", 2 }, { u"", 0 } }, { { u"한글", 2 }, { u"한글날", 3 } } },
			{ "S12", u"hello world", 11, { select(6, 11), type(u"abc") }, { u"hello abc", 9 },
				{ { u"hello world", 11 } }, { { u"hello abc", 9 } } },
			{ "S12b", u"", 0, { type(u"abc"), select_all(), type(u"xy") }, { u"xy", 2 },
				{ { u"abc", 3 }, { u"", 0 } }, { { u"abc", 3 }, { u"xy", 2 } } },
			{ "S12c", u"abcdef", 6, { select(1, 4), backspace(), type(u"Z") }, { u"aZef", 2 },
				{ { u"aef", 1 }, { u"abcdef", 4 } }, { { u"aef", 1 }, { u"aZef", 2 } } },
			{ "S12d", u"abcdef", 6, { select(1, 3), del(), del() }, { u"aef", 1 },
				{ { u"adef", 2 }, { u"abcdef", 3 } }, { { u"adef", 1 }, { u"aef", 1 } } },
			{ "S12e", u"abcdef", 6, { select(1, 3), paste(u"한") }, { u"a한def", 2 },
				{ { u"abcdef", 3 } }, { { u"a한def", 2 } } },
			{ "S12f", u"abcdef", 6, { select(1, 3), drop_selection(), paste(u"한") }, { u"a한def", 2 },
				{ { u"adef", 1 }, { u"abcdef", 3 } }, { { u"adef", 1 }, { u"a한def", 2 } } },
			{ "S12g", u"abcdef", 6, { select(1, 3), paste(u"PP") }, { u"aPPdef", 3 },
				{ { u"abcdef", 3 } }, { { u"aPPdef", 3 } } },
			{ "S12h", u"abcdef", 6, { select(1, 3), drop_selection(), type(u"q") }, { u"aqdef", 2 },
				{ { u"adef", 1 }, { u"abcdef", 3 } }, { { u"adef", 1 }, { u"aqdef", 2 } } },
			{ "S13", u"", 0, { type(u"ab"), insert_plain(u"\n"), type(u"cd") }, { u"ab\ncd", 5 },
				{ { u"ab\n", 3 }, { u"ab", 2 }, { u"", 0 } },
				{ { u"ab", 2 }, { u"ab\n", 3 }, { u"ab\ncd", 5 } } },
			{ "S13b", u"", 0, { type(u"ab"), insert_plain(u"\u2028"), type(u"cd") }, { u"ab\ncd", 5 },
				{ { u"", 0 } }, { { u"ab\ncd", 5 } } },
			{ "S13c", u"", 0, { type(u"ab"), insert_plain(u"XY"), type(u"cd") }, { u"abXYcd", 6 },
				{ { u"", 0 } }, { { u"abXYcd", 6 } } },
			// S14 의 1.5 초 지연은 버퍼에 시간 입력이 없어 조작에 나타나지 않는다.
			{ "S14", u"", 0, { type(u"ab"), type(u"cd") }, { u"abcd", 4 }, { { u"", 0 } }, { { u"abcd", 4 } } },
			{ "S17", u"", 0, { type(u"ab\tcd") }, { u"ab\tcd", 5 }, { { u"", 0 } }, { { u"ab\tcd", 5 } } },
			{ "S18", u"", 0, { type(u"abc"), move_to(0), type(u"X"), move_to(4), type(u"Y") }, { u"XabcY", 5 },
				{ { u"Xabc", 4 }, { u"abc", 0 }, { u"", 0 } },
				{ { u"abc", 3 }, { u"Xabc", 1 }, { u"XabcY", 5 } } },
			{ "S19", u"", 0, { type(u"abc\nd"), undo(), type(u"Q") }, { u"abc\nQ", 5 },
				{ { u"abc\n", 4 }, { u"abc", 3 }, { u"", 0 } }, {} },
			// S21 의 Qt 커서는 편집과 무관한 별도 커서라 최종 커서만 버퍼 기준이다.
			{ "S21", u"aaa", 3,
				{ begin_group(), move_to(0), insert_plain(u"X"), move_to(2), insert_plain(u"Y"), end_group() },
				{ u"XaYaa", 3 }, { { u"aaa", 0 } }, { { u"XaYaa", 3 } } },
			{ "S24", u"foo bar baz", 11, { word_backspace(2) }, { u"foo ", 4 },
				{ { u"foo bar ", 8 }, { u"foo bar baz", 11 } }, { { u"foo bar ", 8 }, { u"foo ", 4 } } },
			{ "S24b", u"foo bar baz", 0, { word_delete(2) }, { u"baz", 0 },
				{ { u"bar baz", 4 }, { u"foo bar baz", 4 } }, { { u"bar baz", 0 }, { u"baz", 0 } } },
			{ "S26", u"", 0, { type(u"a  b") }, { u"a  b", 4 }, { { u"", 0 } }, { { u"a  b", 4 } } },
			{ "S27", u"", 0, { type(u"a.b,c;d") }, { u"a.b,c;d", 7 }, { { u"", 0 } }, { { u"a.b,c;d", 7 } } },
			{ "S28", u"", 0, { type(u"a\U0001F600b"), backspace(2) }, { u"a", 1 },
				{ { u"a\U0001F600b", 4 }, { u"", 0 } }, { { u"a\U0001F600b", 4 }, { u"a", 1 } } },
			{ "S28b", u"x\U0001F600\U0001F600", 3, { backspace(2) }, { u"\U0001F600", 0 },
				{ { u"x\U0001F600\U0001F600", 3 } }, { { u"\U0001F600", 0 } } },
			{ "S29", u"", 0, { type(u"ab"), backspace(), type(u"cd"), backspace() }, { u"ac", 2 },
				{ { u"acd", 3 }, { u"a", 1 }, { u"ab", 2 }, { u"", 0 } },
				{ { u"ab", 2 }, { u"a", 1 }, { u"acd", 3 }, { u"ac", 2 } } },
			{ "S30", u"", 0, { type(u"ab"), move_to(0), type(u"z"), move_to(3), type(u"w") }, { u"zabw", 4 },
				{ { u"zab", 3 }, { u"ab", 0 }, { u"", 0 } },
				{ { u"ab", 2 }, { u"zab", 1 }, { u"zabw", 4 } } },
			{ "S31", u"", 0, { type(u"a \n b") }, { u"a \n b", 5 },
				{ { u"a \n", 3 }, { u"a ", 2 }, { u"", 0 } },
				{ { u"a ", 2 }, { u"a \n", 3 }, { u"a \n b", 5 } } },
			{ "S32", u"", 0, { type(u"abc"), backspace(), undo(), type(u"d") }, { u"abcd", 4 }, { { u"", 0 } }, {} },
			{ "S33", u"", 0, { type(u"abc"), move_to(0), type(u"X"), undo(), move_to(3), type(u"Q") },
				{ u"abcQ", 4 }, { { u"abc", 3 }, { u"", 0 } }, {} },
			{ "S34", u"", 0, { type(u"abc"), undo(), redo(), type(u"d") }, { u"abcd", 4 }, { { u"", 0 } }, {} },
			{ "S36", u"a\n\n\nb", 4, { backspace(3) }, { u"ab", 1 },
				{ { u"a\nb", 2 }, { u"a\n\nb", 3 }, { u"a\n\n\nb", 4 } }, {} },
			{ "S37", u"a\n\n\nb", 1, { del(3) }, { u"ab", 1 },
				{ { u"a\nb", 2 }, { u"a\n\nb", 2 }, { u"a\n\n\nb", 2 } }, {} },
			{ "S39", u"Xab", 3, { backspace(3) }, { u"", 0 }, { { u"Xab", 3 } }, {} },
			{ "S40", u"", 0, { type(u"a"), move_to(0), type(u"bc") }, { u"bca", 2 },
				{ { u"a", 0 }, { u"", 0 } }, {} },
			{ "S41", u"", 0, { type(u"abc"), move_to(0), type(u"X"), move_to(4), type(u"d") }, { u"Xabcd", 5 },
				{ { u"Xabc", 4 }, { u"abc", 0 }, { u"", 0 } }, {} },
			{ "S42", u"abcdef", 6,{ select(1, 3), drop_selection(), del() }, { u"aef", 1 },
				{ { u"adef", 2 }, { u"abcdef", 3 } }, {} },
		});
	}

	// ---- 단순 모델 ------------------------------------------------------------------------

	std::u16string naive_normalise(std::u16string _sText, bool _bDropBom)
	{
		if (_bDropBom && !_sText.empty() && _sText[0] == u'\uFEFF') { _sText.erase(0, 1); }
		std::size_t nAt = 0;
		while ((nAt = _sText.find(u"\r\n")) != std::u16string::npos) { _sText.replace(nAt, 2, u"\n"); }
		std::replace(_sText.begin(), _sText.end(), u'\r', u'\n');
		std::replace(_sText.begin(), _sText.end(), u'\u2029', u'\n');

		std::u16string sPaired;
		for (std::size_t i = 0; i < _sText.size(); ++i)
		{
			const char16_t cUnit = _sText[i];
			if (is_low_surrogate(cUnit) && (i == 0 || !is_high_surrogate(_sText[i - 1]))) { continue; }
			if (is_high_surrogate(cUnit) && (i + 1 == _sText.size() || !is_low_surrogate(_sText[i + 1]))) { continue; }
			sPaired.push_back(cUnit);
		}
		return(sPaired);
	}

	std::vector<std::u16string> split_paragraphs(std::u16string_view _sText)
	{
		std::vector<std::u16string> Result{ u"" };
		for (const char16_t cUnit : _sText)
		{
			if (cUnit == u'\n') { Result.emplace_back(); }
			else { Result.back().push_back(cUnit); }
		}
		return(Result);
	}

	std::size_t count_breaks(std::u16string_view _sText)
	{
		return(static_cast<std::size_t>(std::count(_sText.begin(), _sText.end(), u'\n')));
	}

	void verify_index(const C_EDIT_BUFFER& _Buffer)
	{
		const std::u16string_view sText = _Buffer.Raw();
		const std::vector<std::u16string> Paragraphs = split_paragraphs(sText);
		REQUIRE(_Buffer.Length() == sText.size());
		REQUIRE(_Buffer.ParagraphCount() == Paragraphs.size());

		std::size_t nStart = 0;
		bool bParagraphs = true;
		for (std::size_t i = 0; i < Paragraphs.size(); ++i)
		{
			bParagraphs = bParagraphs && _Buffer.ParagraphStart(i) == nStart
				&& _Buffer.ParagraphLength(i) == Paragraphs[i].size();
			nStart += Paragraphs[i].size() + 1;
		}
		REQUIRE(bParagraphs);

		std::size_t nParagraph = 0;
		bool bPositions = true;
		for (std::size_t i = 0; i <= sText.size(); ++i)
		{
			bPositions = bPositions && _Buffer.ParagraphAt(i) == nParagraph;
			if (i < sText.size() && sText[i] == u'\n') { ++nParagraph; }
		}
		REQUIRE(bPositions);
		REQUIRE(_Buffer.ParagraphAt(sText.size() + 9) == Paragraphs.size() - 1);
	}

	// 배치 캐시가 delta 만 보고 갱신하는 것을 흉내 낸다. 건드리지 않았다고 남은 단위·문단은
	// 새 본문과 같아야 한다.
	void verify_deltas(std::u16string_view _sBefore, const C_EDIT_BUFFER& _Buffer,
		const std::vector<S_EDIT_DELTA>& _Deltas)
	{
		const std::u16string_view sAfter = _Buffer.Raw();
		std::vector<std::optional<char16_t>> Units(_sBefore.begin(), _sBefore.end());
		std::vector<std::optional<std::u16string>> Paragraphs;
		for (std::u16string& sParagraph : split_paragraphs(_sBefore)) { Paragraphs.emplace_back(std::move(sParagraph)); }

		for (const S_EDIT_DELTA& Delta : _Deltas)
		{
			REQUIRE(Delta.nPosition + Delta.nRemoved <= Units.size());
			REQUIRE(Delta.nFirstParagraph + Delta.nRemovedParagraphs <= Paragraphs.size());
			Units.erase(Units.begin() + Delta.nPosition, Units.begin() + Delta.nPosition + Delta.nRemoved);
			Units.insert(Units.begin() + Delta.nPosition, Delta.nInserted, std::nullopt);
			Paragraphs.erase(Paragraphs.begin() + Delta.nFirstParagraph,
				Paragraphs.begin() + Delta.nFirstParagraph + Delta.nRemovedParagraphs);
			Paragraphs.insert(Paragraphs.begin() + Delta.nFirstParagraph, Delta.nInsertedParagraphs, std::nullopt);
		}

		const std::vector<std::u16string> After = split_paragraphs(sAfter);
		REQUIRE(Units.size() == sAfter.size());
		REQUIRE(Paragraphs.size() == After.size());
		bool bKept = true;
		for (std::size_t i = 0; i < Units.size(); ++i) { bKept = bKept && (!Units[i] || *Units[i] == sAfter[i]); }
		for (std::size_t i = 0; i < Paragraphs.size(); ++i)
		{
			bKept = bKept && (!Paragraphs[i] || *Paragraphs[i] == After[i]);
		}
		REQUIRE(bKept);

		// 치환이 하나면 여섯 값을 본문에서 직접 다시 계산할 수 있다.
		if (_Deltas.size() == 1)
		{
			const S_EDIT_DELTA& Delta = _Deltas.front();
			REQUIRE(Delta.nFirstParagraph == count_breaks(_sBefore.substr(0, Delta.nPosition)));
			REQUIRE(Delta.nRemovedParagraphs == count_breaks(_sBefore.substr(Delta.nPosition, Delta.nRemoved)) + 1);
			REQUIRE(Delta.nInsertedParagraphs == count_breaks(sAfter.substr(Delta.nPosition, Delta.nInserted)) + 1);
		}
	}

	std::vector<std::size_t> stops_forward(const C_EDIT_BUFFER& _Buffer)
	{
		std::vector<std::size_t> Stops{ 0 };
		while (Stops.back() < _Buffer.Length()) { Stops.push_back(_Buffer.NextWordStop(Stops.back())); }
		return(Stops);
	}

	void check_word_stops(std::u16string_view _sText, const std::vector<std::size_t>& _Stops)
	{
		C_EDIT_BUFFER Buffer;
		Buffer.Load(_sText);
		INFO(dump(_sText));
		CHECK(stops_forward(Buffer) == _Stops);

		std::vector<std::size_t> Backward{ Buffer.Length() };
		while (Backward.back() > 0) { Backward.push_back(Buffer.PreviousWordStop(Backward.back())); }
		std::reverse(Backward.begin(), Backward.end());
		CHECK(Backward == _Stops);

		// 어느 위치에서든 뒤로 가기는 그보다 작은 가장 큰 정지점이다.
		for (std::size_t nPosition = 1; nPosition <= Buffer.Length(); ++nPosition)
		{
			const auto itStop = std::lower_bound(_Stops.begin(), _Stops.end(), nPosition);
			CHECK(Buffer.PreviousWordStop(nPosition) == *(itStop - 1));
		}
	}

	std::size_t undo_count(C_EDIT_BUFFER& _Buffer)
	{
		std::size_t nCount = 0;
		while (_Buffer.Undo(nullptr)) { ++nCount; }
		return(nCount);
	}
}

// 대응 원본 없음. 측정 M6(p06_newlines.py, p06b_normalize.py)의 개행·특수 문자 표다.
TEST_CASE("적재와 삽입은 개행을 하나로 만들고 평문은 같은 길이다", "[W5-surface][core][text][edit][WTL-CAP-FI-082]")
{
	C_EDIT_BUFFER Buffer;

	Buffer.Load(u"a\r\nb\rc\nd\u2029e");
	CHECK(dump(Buffer.Raw()) == dump(u"a\nb\nc\nd\ne"));
	CHECK(Buffer.ParagraphCount() == 5);

	Buffer.Load(u"a\n\rb");
	CHECK(dump(Buffer.Raw()) == dump(u"a\n\nb"));
	Buffer.Load(u"a\r\r\nb");
	CHECK(dump(Buffer.Raw()) == dump(u"a\n\nb"));

	Buffer.Load(u"\uFEFF\uFEFFx\uFEFF");
	CHECK(dump(Buffer.Raw()) == dump(u"\uFEFFx\uFEFF"));

	Buffer.Load(u"a\u2028b\u00A0c\uFDD0d\uFDD1");
	CHECK(dump(Buffer.Raw()) == dump(u"a\u2028b\u00A0c\uFDD0d\uFDD1"));
	CHECK(dump(Buffer.PlainText()) == dump(u"a\nb c\nd\n"));
	CHECK(Buffer.ParagraphCount() == 1);
	CHECK(dump(Buffer.PlainText({ 1, 4 })) == dump(u"\nb "));
	CHECK(dump(Buffer.PlainText({ 5, 999 })) == dump(u"\nd\n"));
	CHECK(dump(Buffer.PlainText({ 999, 5 })) == dump(u"\nd\n"));
	CHECK(dump(Buffer.PlainText({ 999, 999 })).empty());

	// NUL, 제어 문자, 짝을 이룬 서로게이트까지 나머지는 그대로다.
	const std::u16string sKept = std::u16string(u"\u0085\v\f\u007F\uFFFC\uFFFD\u200B\u202E\t\U0001F600")
		+ std::u16string(1, u'\0') + std::u16string(1, static_cast<char16_t>(0x0001)) + u"z";
	Buffer.Load(sKept);
	CHECK(dump(Buffer.Raw()) == dump(sKept));
	CHECK(dump(Buffer.PlainText()) == dump(sKept));

	Buffer.Load(u"");
	REQUIRE(Buffer.Insert(u"\uFEFF\uFEFFa\r\nb\u2029c\rd", E_EDIT_GROUPING::Block, nullptr));
	CHECK(dump(Buffer.Raw()) == dump(u"\uFEFFa\nb\nc\nd"));
	Buffer.Load(u"");
	REQUIRE(Buffer.Insert(u"\uFEFFa\r\nb", E_EDIT_GROUPING::Mergeable, nullptr));
	CHECK(dump(Buffer.Raw()) == dump(u"\uFEFFa\nb"));
	CHECK(Buffer.Cursor() == 4);

	// 본문 자신을 가리키는 인자.
	Buffer.Load(u"ab\ncd");
	Buffer.SetSelection(0, 2);
	REQUIRE(Buffer.Insert(Buffer.Raw().substr(3, 2), E_EDIT_GROUPING::Block, nullptr));
	CHECK(dump(Buffer.Raw()) == dump(u"cd\ncd"));
}

// 대응 원본 없음. 짝 없는 서로게이트는 UTF-8 로 바꿀 수 없어 저장에서 본문 전체를 잃으므로 들이지 않는다.
TEST_CASE("적재와 삽입은 짝 없는 서로게이트를 버린다", "[W5-surface][core][text][edit][WTL-CAP-FI-082]")
{
	const std::u16string sHigh(1, static_cast<char16_t>(0xD800));
	const std::u16string sLow(1, static_cast<char16_t>(0xDC00));
	C_EDIT_BUFFER Buffer;

	Buffer.Load(u"a" + sHigh + u"b" + sLow + u"c");
	CHECK(dump(Buffer.Raw()) == dump(u"abc"));
	Buffer.Load(sLow + sHigh);
	CHECK(dump(Buffer.Raw()).empty());
	// 앞의 높은 단위만 짝이 없다.
	Buffer.Load(sHigh + u"\U0001F600" + sLow + sHigh);
	CHECK(dump(Buffer.Raw()) == dump(u"\U0001F600"));

	Buffer.Load(u"");
	REQUIRE(Buffer.Insert(u"a" + sHigh + u"b", E_EDIT_GROUPING::Block, nullptr));
	CHECK(dump(Buffer.Raw()) == dump(u"ab"));
	CHECK(Buffer.Cursor() == 2);
	std::vector<S_EDIT_DELTA> Deltas;
	CHECK_FALSE(Buffer.Insert(sHigh, E_EDIT_GROUPING::Mergeable, &Deltas));
	CHECK_FALSE(Buffer.Insert(sLow, E_EDIT_GROUPING::Block, &Deltas));
	CHECK(Deltas.empty());

	// 버려지고 남는 것이 없어도 선택은 지운다.
	Buffer.SetSelection(0, 1);
	REQUIRE(Buffer.Insert(sHigh, E_EDIT_GROUPING::Block, nullptr));
	CHECK(state(Buffer) == "b@0");
}

// 대응 원본 없음. 짝 가운데 위치는 짝의 시작으로, 지우기의 끝은 짝의 끝으로 옮긴다.
TEST_CASE("서로게이트 쌍 가운데를 가리키는 선택과 지우기는 쌍 경계로 옮긴다",
	"[W5-surface][core][text][edit][WTL-CAP-TI-003]")
{
	C_EDIT_BUFFER Buffer;
	Buffer.Load(u"a\U0001F600\U0001F600b");

	Buffer.SetSelection(2, 2);
	CHECK(Buffer.Anchor() == 1);
	CHECK(Buffer.Cursor() == 1);
	Buffer.SetSelection(4, 2);
	CHECK(Buffer.Anchor() == 3);
	CHECK(Buffer.Cursor() == 1);

	std::vector<S_EDIT_DELTA> Deltas;
	// 쌍 가운데의 빈 범위는 지울 것이 없다.
	CHECK_FALSE(Buffer.Erase({ 2, 2 }, E_EDIT_GROUPING::Mergeable, &Deltas));
	CHECK(Deltas.empty());

	REQUIRE(Buffer.Erase({ 2, 3 }, E_EDIT_GROUPING::Block, &Deltas));
	CHECK(dump(Buffer.Raw()) == dump(u"a\U0001F600b"));
	CHECK(Buffer.Cursor() == 1);
	REQUIRE(Buffer.Undo(nullptr));
	REQUIRE(Buffer.Erase({ 0, 2 }, E_EDIT_GROUPING::Block, nullptr));
	CHECK(dump(Buffer.Raw()) == dump(u"\U0001F600b"));
}

// 대응 원본 없음. 측정 M1.2 S15(setPlainText/clear 가 undo/redo 를 비운다)와 M2 다.
TEST_CASE("적재는 undo 와 redo 를 비우고 커서를 처음에 둔다", "[W5-surface][core][text][edit][WTL-CAP-TI-007]")
{
	C_EDIT_BUFFER Buffer;
	Buffer.Insert(u"ab", E_EDIT_GROUPING::Mergeable, nullptr);
	Buffer.Insert(u"cd", E_EDIT_GROUPING::Block, nullptr);
	REQUIRE(Buffer.Undo(nullptr));
	REQUIRE(Buffer.CanUndo());
	REQUIRE(Buffer.CanRedo());

	Buffer.Load(u"zzz");
	CHECK_FALSE(Buffer.CanUndo());
	CHECK_FALSE(Buffer.CanRedo());
	CHECK_FALSE(Buffer.Undo(nullptr));
	CHECK_FALSE(Buffer.Redo(nullptr));
	CHECK(state(Buffer) == "zzz@0");
}

// 대응 원본 없음. 측정 M1.2, M2 의 undo 단계표다(p01_undo.py, p01b_undo_detail.py, p01d_merge_rule.py).
TEST_CASE("측정한 undo 단계와 커서를 그대로 재현한다", "[W5-surface][core][text][edit][WTL-CAP-FI-082]")
{
	for (const S_UNDO_CASE& Case : undo_cases())
	{
		INFO(Case.pId);
		C_EDIT_BUFFER Buffer;
		Buffer.Load(Case.sPreset);
		Buffer.SetSelection(Case.nPresetCursor, Case.nPresetCursor);
		for (const Action& Step : Case.Actions) { Step(Buffer); }
		CHECK(state(Buffer) == expected(Case.Final));

		std::vector<std::string> Undone;
		while (Buffer.Undo(nullptr)) { Undone.push_back(state(Buffer)); }
		CHECK(Undone == expected(Case.Undo));

		std::vector<std::string> Redone;
		while (Buffer.Redo(nullptr)) { Redone.push_back(state(Buffer)); }
		if (!Case.Redo.empty()) { CHECK(Redone == expected(Case.Redo)); }
		CHECK(dump(Buffer.PlainText()) == dump(Case.Final.sText));
	}
}

// 대응 원본 없음. 측정 M1.1 의 병합 규칙 중 단계표에 없는 경계다.
TEST_CASE("Block 과 묶음 안의 편집은 앞 단계와 합치지 않는다", "[W5-surface][core][text][edit]")
{
	C_EDIT_BUFFER Buffer;

	Buffer.Load(u"abcd");
	Buffer.Erase({ 3, 4 }, E_EDIT_GROUPING::Block, nullptr);
	Buffer.Erase({ 2, 3 }, E_EDIT_GROUPING::Mergeable, nullptr);
	CHECK(undo_count(Buffer) == 2);

	Buffer.Load(u"abcd");
	Buffer.Erase({ 3, 4 }, E_EDIT_GROUPING::Mergeable, nullptr);
	Buffer.Erase({ 2, 3 }, E_EDIT_GROUPING::Block, nullptr);
	CHECK(undo_count(Buffer) == 2);

	Buffer.Load(u"abcd");
	Buffer.BeginGroup();
	Buffer.Erase({ 3, 4 }, E_EDIT_GROUPING::Mergeable, nullptr);
	Buffer.EndGroup();
	Buffer.Erase({ 2, 3 }, E_EDIT_GROUPING::Mergeable, nullptr);
	CHECK(undo_count(Buffer) == 2);

	Buffer.Load(u"abcd");
	Buffer.Erase({ 3, 4 }, E_EDIT_GROUPING::Mergeable, nullptr);
	Buffer.BeginGroup();
	Buffer.Erase({ 2, 3 }, E_EDIT_GROUPING::Mergeable, nullptr);
	Buffer.EndGroup();
	CHECK(undo_count(Buffer) == 2);

	Buffer.Load(u"");
	Buffer.Insert(u"a", E_EDIT_GROUPING::Mergeable, nullptr);
	Buffer.BeginGroup();
	Buffer.Insert(u"b", E_EDIT_GROUPING::Mergeable, nullptr);
	Buffer.EndGroup();
	CHECK(undo_count(Buffer) == 2);

	Buffer.Load(u"");
	Buffer.Insert(u"a", E_EDIT_GROUPING::Mergeable, nullptr);
	Buffer.Insert(u"b\nc", E_EDIT_GROUPING::Mergeable, nullptr);
	CHECK(undo_count(Buffer) == 2);
}

// 대응 원본 없음. 측정 M2(redo 폐기, 선택 비복원)와 M4.4(경계에서는 아무 일도 없다)다.
TEST_CASE("빈 편집은 흔적이 없고 묶음은 가장 바깥에서 닫힌다", "[W5-surface][core][text][edit]")
{
	C_EDIT_BUFFER Buffer;
	Buffer.Load(u"ab");
	Buffer.SetSelection(2, 2);
	Buffer.Insert(u"c", E_EDIT_GROUPING::Mergeable, nullptr);
	REQUIRE(Buffer.Undo(nullptr));

	std::vector<S_EDIT_DELTA> Deltas;
	CHECK_FALSE(Buffer.Insert(u"", E_EDIT_GROUPING::Mergeable, &Deltas));
	CHECK_FALSE(Buffer.Insert(u"\uFEFF", E_EDIT_GROUPING::Block, &Deltas));
	CHECK_FALSE(Buffer.Erase({ 1, 1 }, E_EDIT_GROUPING::Mergeable, &Deltas));
	CHECK_FALSE(Buffer.Erase({ 7, 9 }, E_EDIT_GROUPING::Mergeable, &Deltas));
	Buffer.BeginGroup();
	Buffer.BeginGroup();
	Buffer.EndGroup();
	Buffer.EndGroup();
	Buffer.EndGroup();
	Buffer.SetSelection(99, 1);
	CHECK(Buffer.Anchor() == 2);
	CHECK(Buffer.Cursor() == 1);
	CHECK(Buffer.HasSelection());
	CHECK(Buffer.Selection() == S_TEXT_RANGE{ 1, 2 });
	CHECK(Deltas.empty());
	CHECK(Buffer.CanRedo());
	CHECK_FALSE(Buffer.CanUndo());

	// 새 편집은 redo 를 버린다.
	CHECK(Buffer.Insert(u"", E_EDIT_GROUPING::Mergeable, &Deltas));
	CHECK_FALSE(Buffer.CanRedo());
	CHECK(state(Buffer) == "a@1");
	REQUIRE(Buffer.Undo(nullptr));
	CHECK(state(Buffer) == "ab@2");

	// 선택 치환의 delta 는 적용 순서대로 뒤에 붙는다.
	Buffer.Load(u"ab\ncd");
	Buffer.SetSelection(1, 4);
	Deltas.clear();
	REQUIRE(Buffer.Insert(u"X\nY", E_EDIT_GROUPING::Block, &Deltas));
	CHECK(Deltas == std::vector<S_EDIT_DELTA>{ { 1, 3, 0, 0, 2, 1 }, { 1, 0, 3, 0, 1, 2 } });
	REQUIRE(Buffer.Undo(&Deltas));
	CHECK(Deltas.size() == 4);
	CHECK(Deltas[2] == S_EDIT_DELTA{ 1, 3, 0, 0, 2, 1 });
	CHECK(Deltas[3] == S_EDIT_DELTA{ 1, 0, 3, 0, 1, 2 });
	REQUIRE(Buffer.Redo(&Deltas));
	CHECK(Deltas.size() == 6);
	CHECK(state(Buffer) == "aX\\u000AYd@4");

	// 겹친 묶음은 바깥 EndGroup 까지 한 단계다.
	Buffer.Load(u"");
	Buffer.BeginGroup();
	Buffer.Insert(u"a", E_EDIT_GROUPING::Mergeable, nullptr);
	Buffer.BeginGroup();
	Buffer.Insert(u"b", E_EDIT_GROUPING::Mergeable, nullptr);
	Buffer.EndGroup();
	Buffer.Insert(u"c", E_EDIT_GROUPING::Mergeable, nullptr);
	Buffer.EndGroup();
	CHECK(undo_count(Buffer) == 1);
	CHECK(state(Buffer) == "@0");
}

// 대응 원본 없음. 문단 색인과 delta 는 이식에서 배치 캐시를 위해 새로 생긴 계약이라
// 본문을 다시 훑는 단순 모델과 대조한다. 병합 판단은 모델에 옮기지 않고 undo/redo 뒤의
// 본문이 앞 시점의 본문과 같은지로만 본다.
TEST_CASE("무작위 편집열에서 문단 색인과 delta 와 undo 가 단순 모델과 일치한다",
	"[W5-surface][core][text][edit][WTL-CAP-TI-003]")
{
	const std::vector<std::u16string> Pieces{ u"a", u"b", u"Z", u" ", u".", u"\n", u"\r\n", u"\r", u"\u2029",
		u"\u2028", u"\u00A0", u"한", u"\U0001F600", u"xy\nz", u"\n\n", u"\uFEFF", u"",
		std::u16string(1, static_cast<char16_t>(0xD800)), std::u16string(1, static_cast<char16_t>(0xDC00)) };

	std::mt19937 Random(20261224u);
	const auto pick = [&Random](std::size_t _nCount) { return(static_cast<std::size_t>(Random()) % _nCount); };

	C_EDIT_BUFFER Buffer;
	Buffer.Load(u"첫 줄\n둘째 줄\n\n끝");
	const std::u16string sInitial = u"첫 줄\n둘째 줄\n\n끝";
	std::u16string sModel = sInitial;
	std::size_t nAnchor = 0;
	std::size_t nCursor = 0;
	std::vector<std::u16string> UndoTexts;
	std::vector<std::u16string> RedoTexts;

	std::vector<S_EDIT_DELTA> Deltas;

	// 짝 가운데 위치를 버퍼 계약대로 옮기는 모델.
	const auto snapped = [&sModel](std::size_t _nAt, bool _bForward)
	{
		std::size_t nAt = std::min(_nAt, sModel.size());
		if (nAt > 0 && nAt < sModel.size() && is_low_surrogate(sModel[nAt]) && is_high_surrogate(sModel[nAt - 1]))
		{
			nAt = _bForward ? nAt + 1 : nAt - 1;
		}
		return(nAt);
	};
	const auto move_random = [&]()
	{
		const std::size_t nTo = pick(sModel.size() + 3);
		const std::size_t nFrom = (pick(3) == 0) ? pick(sModel.size() + 3) : nTo;
		Buffer.SetSelection(nFrom, nTo);
		nAnchor = snapped(nFrom, false);
		nCursor = snapped(nTo, false);
	};
	const auto insert_random = [&](E_EDIT_GROUPING _eGrouping)
	{
		const std::u16string& sPiece = Pieces[pick(Pieces.size())];
		const std::u16string sInserted = naive_normalise(sPiece, _eGrouping == E_EDIT_GROUPING::Block);
		const std::size_t nStart = std::min(nAnchor, nCursor);
		const std::size_t nLength = std::max(nAnchor, nCursor) - nStart;
		const bool bChanged = !sInserted.empty() || nLength != 0;
		REQUIRE(Buffer.Insert(sPiece, _eGrouping, &Deltas) == bChanged);
		if (bChanged)
		{
			sModel.replace(nStart, nLength, sInserted);
			nAnchor = nCursor = nStart + sInserted.size();
		}
		return(bChanged);
	};
	const auto erase_range = [&](S_TEXT_RANGE _Range, E_EDIT_GROUPING _eGrouping)
	{
		const std::size_t nStart = std::min(_Range.nStart, sModel.size());
		const std::size_t nEnd = std::min(_Range.nEnd, sModel.size());
		// 쌍 확장은 빈 범위 판정 뒤다. 지우기 전의 본문으로 먼저 계산한다.
		const std::size_t nFrom = snapped(nStart, false);
		const std::size_t nTo = snapped(nEnd, true);
		REQUIRE(Buffer.Erase(_Range, _eGrouping, &Deltas) == (nStart < nEnd));
		if (nStart < nEnd)
		{
			sModel.erase(nFrom, nTo - nFrom);
			nAnchor = nCursor = nFrom;
		}
		return(nStart < nEnd);
	};

	for (int nStep = 0; nStep < 4000; ++nStep)
	{
		INFO("단계 " << nStep);
		const std::u16string sBefore = sModel;
		Deltas.clear();
		const std::size_t nKind = pick(100);
		bool bEdited = false;

		if (sModel.size() > 240)
		{
			const std::size_t nStart = pick(100);
			bEdited = erase_range({ nStart, nStart + 120 }, E_EDIT_GROUPING::Block);
		}
		else if (nKind < 30) { bEdited = insert_random(E_EDIT_GROUPING::Mergeable); }
		else if (nKind < 38) { bEdited = insert_random(E_EDIT_GROUPING::Block); }
		else if (nKind < 50) { bEdited = erase_range(Buffer.BackspaceRange(), E_EDIT_GROUPING::Mergeable); }
		else if (nKind < 58) { bEdited = erase_range({ nCursor, nCursor + 1 }, E_EDIT_GROUPING::Mergeable); }
		else if (nKind < 63)
		{
			const std::size_t nStart = pick(sModel.size() + 3);
			bEdited = erase_range({ nStart, nStart + pick(12) }, E_EDIT_GROUPING::Block);
		}
		else if (nKind < 73) { move_random(); }
		else if (nKind < 78)
		{
			Buffer.BeginGroup();
			for (std::size_t i = 0, nCount = 1 + pick(3); i < nCount; ++i)
			{
				move_random();
				if (pick(3) == 0) { bEdited = erase_range({ nCursor, nCursor + pick(5) }, E_EDIT_GROUPING::Block) || bEdited; }
				else { bEdited = insert_random(E_EDIT_GROUPING::Mergeable) || bEdited; }
			}
			Buffer.EndGroup();
		}
		else if (nKind < 90)
		{
			if (Buffer.Undo(&Deltas))
			{
				sModel = Buffer.Raw();
				bool bFound = false;
				while (!bFound && !UndoTexts.empty())
				{
					bFound = (UndoTexts.back() == sModel);
					UndoTexts.pop_back();
				}
				REQUIRE(bFound);
				RedoTexts.push_back(sBefore);
				REQUIRE(Buffer.Anchor() == Buffer.Cursor());
				nAnchor = nCursor = Buffer.Cursor();
			}
			else
			{
				REQUIRE(dump(sModel) == dump(sInitial));
			}
		}
		else
		{
			const bool bRedone = Buffer.Redo(&Deltas);
			REQUIRE(bRedone == !RedoTexts.empty());
			if (bRedone)
			{
				sModel = RedoTexts.back();
				RedoTexts.pop_back();
				UndoTexts.push_back(sBefore);
				REQUIRE(Buffer.Anchor() == Buffer.Cursor());
				nAnchor = nCursor = Buffer.Cursor();
			}
		}

		if (bEdited)
		{
			UndoTexts.push_back(sBefore);
			RedoTexts.clear();
			REQUIRE_FALSE(Buffer.CanRedo());
		}

		REQUIRE(dump(Buffer.Raw()) == dump(sModel));
		REQUIRE(Buffer.Anchor() == nAnchor);
		REQUIRE(Buffer.Cursor() == nCursor);
		verify_index(Buffer);
		verify_deltas(sBefore, Buffer, Deltas);
	}

	while (Buffer.Redo(nullptr)) {}
	const std::u16string sLast(Buffer.Raw());
	while (Buffer.Undo(nullptr)) { verify_index(Buffer); }
	CHECK(dump(Buffer.Raw()) == dump(sInitial));
	while (Buffer.Redo(nullptr)) { verify_index(Buffer); }
	CHECK(dump(Buffer.Raw()) == dump(sLast));
}

// 대응 원본 없음. 측정 M4.2(p04_keys.py)의 낱말 정지점이다.
TEST_CASE("낱말 정지점은 양방향 모두 측정값과 같다", "[W5-surface][core][text][edit]")
{
	check_word_stops(u"foo, bar  baz.qux 한글단어 테스트\nnext", { 0, 3, 5, 10, 13, 14, 18, 23, 26, 27, 31 });
	check_word_stops(u"  lead", { 0, 2, 6 });
	check_word_stops(u"abc_def-ghi jkl123 4.5", { 0, 7, 8, 12, 19, 20, 21, 22 });
	check_word_stops(u"e.g. don't stop", { 0, 1, 2, 3, 5, 8, 9, 11, 15 });
	check_word_stops(u"a\U0001F600 b", { 0, 4, 5 });
	check_word_stops(u"한글ABC123!?\u2026", { 0, 8, 10, 11 });
	check_word_stops(u"a\tb   c", { 0, 2, 6, 7 });
	check_word_stops(u"가나다\u3002라마", { 0, 6 });
	check_word_stops(u"a \n\n b", { 0, 2, 3, 4, 5, 6 });
	check_word_stops(u"", { 0 });

	for (const char16_t cSeparator : std::u16string(u".,?!@#$:;-<>[](){}=/+%&^*'\"`~|\\"))
	{
		check_word_stops(std::u16string(u"ab") + cSeparator + u"cd", { 0, 2, 3, 5 });
	}
	for (const char16_t cJoined : std::u16string(
		u"_\u00B7\u3001\u3002\uFF0C\uFF0E\u300C\u300D\u201C\u201D\u2018\u2019\u2026\u2013\u2014"
		u"\u00B0\u00B1\u00D7\uFF01\uFF1F\uFF1A\uFF08\uFF09\u20AC\u20A9\u00A7\u2022\u200B\u200D"))
	{
		check_word_stops(std::u16string(u"ab") + cJoined + u"cd", { 0, 5 });
	}
	for (const char16_t cSpace : std::u16string(u" \t\u00A0\u3000\u2028"))
	{
		check_word_stops(std::u16string(u"ab") + cSpace + u"cd", { 0, 3, 5 });
	}

	C_EDIT_BUFFER Buffer;
	Buffer.Load(u"ab cd");
	CHECK(Buffer.NextWordStop(99) == 5);
	CHECK(Buffer.PreviousWordStop(99) == 3);
}

// 대응 원본 없음. 측정 M5(p05_mouse.py)의 더블클릭 선택이다.
TEST_CASE("낱말 선택은 끝 공백을 빼고 공백에서는 앞 낱말을 고른다", "[W5-surface][core][text][edit]")
{
	C_EDIT_BUFFER Buffer;
	Buffer.Load(u"foo, bar  baz.qux\nhello world 한글단어\n\nlast line");
	REQUIRE(Buffer.Length() == 45);

	const auto word = [&Buffer](std::size_t _nPosition)
	{
		const S_TEXT_RANGE Range = Buffer.WordAt(_nPosition);
		return(std::to_string(Range.nStart) + "," + std::to_string(Range.nEnd));
	};
	CHECK(word(0) == "0,3");
	CHECK(word(2) == "0,3");
	CHECK(word(3) == "3,4");
	CHECK(word(4) == "3,4");
	CHECK(word(5) == "5,8");
	CHECK(word(8) == "5,8");
	CHECK(word(9) == "5,8");
	CHECK(word(13) == "13,14");
	CHECK(word(14) == "14,17");
	CHECK(word(17) == "14,17");
	CHECK(word(18) == "18,23");
	CHECK(word(23) == "18,23");
	CHECK(word(24) == "24,29");
	CHECK(word(30) == "30,34");
	CHECK(word(35) == "35,35");
	CHECK(word(45) == "41,45");
	CHECK(word(999) == "41,45");

	// 문단 앞머리 공백은 그 자리의 빈 범위다. 다른 문단은 넘보지 않는다.
	Buffer.Load(u"  lead");
	CHECK(word(0) == "0,0");
	CHECK(word(1) == "1,1");
	CHECK(word(2) == "2,6");
	Buffer.Load(u"a\n   ");
	CHECK(word(2) == "2,2");
	CHECK(word(5) == "5,5");
	Buffer.Load(u"");
	CHECK(word(0) == "0,0");

	// 줄 끝은 앞 글자가 일반 글자일 때만 낱말이다. 구분자·공백 뒤는 빈 범위다.
	Buffer.Load(u"foo");
	CHECK(word(3) == "0,3");
	Buffer.Load(u"foo)");
	CHECK(word(4) == "4,4");
	Buffer.Load(u"foo bar ");
	CHECK(word(8) == "8,8");
	Buffer.Load(u"foo) bar");
	CHECK(word(4) == "3,4");
	Buffer.Load(u"foo\u00A0\nx");
	CHECK(word(4) == "4,4");
	Buffer.Load(u"a\U0001F600");
	CHECK(word(3) == "0,3");
}

// 대응 원본 없음. 측정 M4.1 - Backspace 는 클러스터가 아니라 코드 포인트 하나를 지운다.
TEST_CASE("BackspaceRange 는 커서 앞 코드 포인트 하나다", "[W5-surface][core][text][edit][WTL-CAP-TI-003]")
{
	const auto at_end = [](std::u16string_view _sText)
	{
		C_EDIT_BUFFER Buffer;
		Buffer.Load(_sText);
		Buffer.SetSelection(_sText.size(), _sText.size());
		return(Buffer.BackspaceRange());
	};

	CHECK(at_end(u"a\U0001F600") == S_TEXT_RANGE{ 1, 3 });
	CHECK(at_end(u"ae\u0301") == S_TEXT_RANGE{ 2, 3 });
	CHECK(at_end(u"\U0001F468\u200D\U0001F469\u200D\U0001F467") == S_TEXT_RANGE{ 6, 8 });
	CHECK(at_end(u"\U0001F44D\U0001F3FD") == S_TEXT_RANGE{ 2, 4 });
	CHECK(at_end(u"\U0001F1F0\U0001F1F7\U0001F1FA\U0001F1F8") == S_TEXT_RANGE{ 6, 8 });
	CHECK(at_end(u"1\uFE0F\u20E3") == S_TEXT_RANGE{ 2, 3 });
	CHECK(at_end(u"\u1112\u1161\u11AB") == S_TEXT_RANGE{ 2, 3 });
	CHECK(at_end(u"\u314E\u314F\u3134") == S_TEXT_RANGE{ 2, 3 });
	CHECK(at_end(u"\u2764\uFE0F") == S_TEXT_RANGE{ 1, 2 });
	// 짝 없는 서로게이트는 적재에서 버려져 앞 글자가 한 단위다.
	CHECK(at_end(std::u16string(u"a") + static_cast<char16_t>(0xDC00)) == S_TEXT_RANGE{ 0, 1 });
	CHECK(at_end(u"") == S_TEXT_RANGE{ 0, 0 });

	C_EDIT_BUFFER Buffer;
	Buffer.Load(u"abc");
	Buffer.SetSelection(0, 2);
	CHECK(Buffer.BackspaceRange() == S_TEXT_RANGE{ 1, 2 });
}
