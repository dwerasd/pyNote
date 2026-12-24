#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// core 계층. Win32/WTL/DirectWrite 헤더를 포함하지 않는다(tools/gates 격리 게이트가 강제).

namespace pynote::core::text
{
	struct S_TEXT_RANGE
	{
		std::size_t nStart{ 0 };
		std::size_t nEnd{ 0 };
		bool operator==(const S_TEXT_RANGE&) const = default;
	};

	// 한 번의 치환. 좌표는 UTF-16 단위이고 nPosition 은 치환 시작점이다.
	// 문단 [nFirstParagraph, +nRemovedParagraphs) 이 [nFirstParagraph, +nInsertedParagraphs) 로 바뀐다.
	struct S_EDIT_DELTA
	{
		std::size_t nPosition{ 0 };
		std::size_t nRemoved{ 0 };
		std::size_t nInserted{ 0 };
		std::size_t nFirstParagraph{ 0 };
		std::size_t nRemovedParagraphs{ 0 };
		std::size_t nInsertedParagraphs{ 0 };
		bool operator==(const S_EDIT_DELTA&) const = default;
	};

	// Mergeable = 글자 하나씩 치는 편집, Block = 붙여넣기·확정·낱말 삭제·선택 삭제처럼 앞 단계와 합치지 않는 편집.
	enum class E_EDIT_GROUPING { Mergeable, Block };

	// 편집 본문. 문단 구분자는 '\n' 하나뿐이고 모든 위치는 UTF-16 단위다.
	// 범위를 벗어난 위치·문단 번호는 끝으로 클램프한다.
	// 짝 없는 서로게이트는 본문에 들어오지 않고, 짝 가운데 위치는 짝의 시작(지우기의 끝은 짝의 끝)으로 옮긴다.
	class C_EDIT_BUFFER
	{
	public:
		void Load(std::u16string_view _sText);
		std::u16string PlainText() const;
		std::u16string PlainText(S_TEXT_RANGE _Range) const;
		std::u16string_view Raw() const noexcept;
		std::size_t Length() const noexcept;

		std::size_t ParagraphCount() const noexcept;
		std::size_t ParagraphStart(std::size_t _nParagraph) const;
		std::size_t ParagraphLength(std::size_t _nParagraph) const;
		std::size_t ParagraphAt(std::size_t _nPosition) const;

		std::size_t Anchor() const noexcept;
		std::size_t Cursor() const noexcept;
		S_TEXT_RANGE Selection() const noexcept;
		bool HasSelection() const noexcept;
		void SetSelection(std::size_t _nAnchor, std::size_t _nCursor) noexcept;

		bool Insert(std::u16string_view _sText, E_EDIT_GROUPING _eGrouping, std::vector<S_EDIT_DELTA>* _pDeltas);
		bool Erase(S_TEXT_RANGE _Range, E_EDIT_GROUPING _eGrouping, std::vector<S_EDIT_DELTA>* _pDeltas);
		// _EditCursor 는 Qt beginEditBlock 이 기억하는 커서다. 묶음의 첫 명령이 다른 자리에서 시작하면
		// undo 는 커서를 여기에 둔다. 바깥 묶음의 값만 쓴다.
		void BeginGroup(std::optional<std::size_t> _EditCursor = std::nullopt);
		void EndGroup();
		bool CanUndo() const noexcept;
		bool CanRedo() const noexcept;
		bool Undo(std::vector<S_EDIT_DELTA>* _pDeltas);
		bool Redo(std::vector<S_EDIT_DELTA>* _pDeltas);

		S_TEXT_RANGE BackspaceRange() const noexcept;
		std::size_t NextWordStop(std::size_t _nPosition) const;
		std::size_t PreviousWordStop(std::size_t _nPosition) const;
		S_TEXT_RANGE WordAt(std::size_t _nPosition) const;

	private:
		struct S_COMMAND
		{
			bool bInsert{ false };
			E_EDIT_GROUPING eGrouping{ E_EDIT_GROUPING::Block };
			std::size_t nPosition{ 0 };
			std::u16string sText;
			// 삽입 명령이 끝난 시점의 누적 삽입 단위 수. 제거 명령은 쓰지 않는다.
			std::size_t nInsertSerial{ 0 };
		};

		// undo 한 번의 단위.
		struct S_STEP
		{
			bool bGroup{ false };
			std::vector<S_COMMAND> Commands;
			// 있으면 undo 뒤의 커서는 여기다.
			std::optional<std::size_t> UndoCursor;
		};

		void Replace(std::size_t _nPosition, std::size_t _nRemoved, std::u16string_view _sInserted,
			std::vector<S_EDIT_DELTA>* _pDeltas);
		void Record(S_COMMAND&& _Command);
		bool TryMerge(const S_COMMAND& _Command);

		// CEILING: 연속 문자열 + 문단 시작 벡터라 편집마다 꼬리와 뒤 문단 시작을 옮긴다(O(문서)).
		// 상향 경로 = piece table 또는 gap buffer.
		std::u16string m_sText;
		std::vector<std::size_t> m_ParagraphStarts{ 0 };

		std::vector<S_STEP> m_UndoSteps;
		std::vector<S_STEP> m_RedoSteps;
		std::size_t m_nAnchor{ 0 };
		std::size_t m_nCursor{ 0 };
		// undo/redo 로 되감지 않는 단조 계수. 삽입 병합의 "그 뒤로 삽입이 없었다" 판정에 쓴다.
		std::size_t m_nInsertedUnits{ 0 };
		std::size_t m_nGroupDepth{ 0 };
		// 열린 묶음의 단계가 m_UndoSteps 끝에 이미 만들어졌는가.
		bool m_bGroupStepOpen{ false };
		// 바깥 묶음을 열 때 받은 편집 커서.
		std::optional<std::size_t> m_EditCursor;
	};
}
