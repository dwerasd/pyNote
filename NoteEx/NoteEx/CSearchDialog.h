#pragma once

// 원본 ui/search_dialog.py 의 SearchDialog 이식이다. 검색 계획(core)과 결과 열기·기록은 주입한다.

#include <windows.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// core 헤더는 windows.h 의 CreateEvent 매크로와 섞이면 안 되므로 여기서는 전방 선언만 둔다.
namespace pynote::core::application { class C_SEARCH_RESULT_PLANNER; }

namespace pynote::shell
{
	// 입력 칸 본문에서 IME 조합 문자열을 걷어 낸 확정 본문. 원본 QLineEdit 는 조합 중인 글자를
	// 검색하지 않는다(textChanged 는 확정분만 낸다). _nCaret 은 UTF-16 단위다.
	std::wstring CommittedQueryText(
		const std::wstring& _sText, std::size_t _nCaret, const std::wstring& _sComposition);

	struct S_SEARCH_DIALOG_PORTS
	{
		std::shared_ptr<const pynote::core::application::C_SEARCH_RESULT_PLANNER> Planner;
		// 원본 result_activated(document_id, card_id | None). 창은 부르기 전에 숨는다.
		std::function<void(const std::string&, const std::optional<std::string>&)> Activate;
		std::function<void(const std::string&)> ReportError;
		// 비우면 IMM 의 현재 조합 문자열을 읽는다.
		std::function<std::wstring(HWND)> ReadComposition;
	};
}

class C_SEARCH_DIALOG final
{
public:
	C_SEARCH_DIALOG() = default;
	~C_SEARCH_DIALOG();
	C_SEARCH_DIALOG(const C_SEARCH_DIALOG&) = delete;
	C_SEARCH_DIALOG& operator=(const C_SEARCH_DIALOG&) = delete;

	bool Initialize(HINSTANCE _hInstance);
	void SetPorts(pynote::shell::S_SEARCH_DIALOG_PORTS _Ports);
	void Show(HWND _hOwner);
	void Hide();
	void Destroy();
	bool IsVisible() const noexcept;
	HWND Hwnd() const noexcept { return m_hWnd; }
	HWND QueryHwnd() const noexcept { return m_hQuery; }
	HWND LabelHwnd() const noexcept { return m_hLabel; }
	HWND ResultsHwnd() const noexcept { return m_hResults; }
	HWND ClearHwnd() const noexcept { return m_hClear; }
	HWND PlaceholderHwnd() const noexcept { return m_hPlaceholder; }

	// 원본 search(query). 입력 칸의 글자는 건드리지 않는다.
	void Search(std::wstring_view _sQuery);
	// 원본 _activate(item). 범위 밖 행이면 아무것도 하지 않는다.
	void ActivateRow(int _nRow);

private:
	struct S_TARGET
	{
		std::string sDocumentId;
		std::optional<std::string> sCardId;
	};

	static LRESULT CALLBACK WindowProcedure(HWND, UINT, WPARAM, LPARAM);
	static LRESULT CALLBACK QuerySubclass(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
	static LRESULT CALLBACK ResultsSubclass(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
	LRESULT handle_message_(UINT, WPARAM, LPARAM);
	bool create_children_(HINSTANCE _hInstance);
	void layout_();
	void layout_query_children_();
	void apply_font_();
	void on_query_changed_();
	std::wstring committed_text_() const;
	void resize_columns_();
	void stretch_last_column_();
	void center_over_(HWND _hOwner);
	int scale_(int _nLogical) const noexcept;

	pynote::shell::S_SEARCH_DIALOG_PORTS m_Ports;
	std::vector<S_TARGET> m_Targets;
	// 원본 textChanged 는 확정 본문이 달라질 때만 낸다.
	std::wstring m_sLastQuery;
	HWND m_hWnd{ nullptr };
	HWND m_hQuery{ nullptr };
	HWND m_hPlaceholder{ nullptr };
	HWND m_hClear{ nullptr };
	HWND m_hLabel{ nullptr };
	HWND m_hResults{ nullptr };
	HWND m_hLastFocus{ nullptr };
	HFONT m_hFont{ nullptr };
	POINT m_MoveStart{};
	UINT m_nDpi{ USER_DEFAULT_SCREEN_DPI };
	int m_nMatchContentWidth{ 0 };
	bool m_bInImeMessage{ false };
	bool m_bUserMoved{ false };
};
