#pragma once

// 파이썬 원본 ui/document_page.py open_card_trash 의 "카드 휴지통" 대화상자다. 복구·완전 삭제의
// 처리는 페이지가 주입한다.

#include <windows.h>

#include <functional>
#include <string>
#include <utility>
#include <vector>

struct S_CARD_TRASH_ITEM
{
	std::string sCardId;
	std::wstring sText;
};

class C_CARD_TRASH_DIALOG final
{
public:
	static constexpr int IDC_LIST = 2231;
	static constexpr int IDC_RESTORE = 2232;
	static constexpr int IDC_PURGE = 2233;

	// 고른 카드의 id 를 받는다. 닫으려면 처리 안에서 Close() 를 부른다.
	using Action = std::function<void(C_CARD_TRASH_DIALOG&, const std::string& _sCardId)>;

	C_CARD_TRASH_DIALOG(std::vector<S_CARD_TRASH_ITEM> _Items, Action _Restore, Action _Purge)
		: m_Items(std::move(_Items)), m_Restore(std::move(_Restore)), m_Purge(std::move(_Purge)) {}
	~C_CARD_TRASH_DIALOG();
	C_CARD_TRASH_DIALOG(const C_CARD_TRASH_DIALOG&) = delete;
	C_CARD_TRASH_DIALOG& operator=(const C_CARD_TRASH_DIALOG&) = delete;

	// 만들어 보인다. 이미 열려 있으면 참이다.
	bool Open(HINSTANCE _hInstance, HWND _hOwner);
	// 열고 닫힐 때까지 메시지를 돌린다(원본 exec 의 ApplicationModal). WM_QUIT 는 다시 게시한다.
	void RunModal(HINSTANCE _hInstance, HWND _hOwner);
	void Close();

	HWND Hwnd() const noexcept { return(m_hWnd); }
	HWND ListHwnd() const noexcept { return(m_hList); }

private:
	static LRESULT CALLBACK window_procedure(HWND, UINT, WPARAM, LPARAM);
	void act_(const Action& _Action);
	void layout_();
	void apply_font_();

	std::vector<S_CARD_TRASH_ITEM> m_Items;
	Action m_Restore;
	Action m_Purge;
	HWND m_hWnd{ nullptr };
	HWND m_hOwner{ nullptr };
	HWND m_hLabel{ nullptr };
	HWND m_hList{ nullptr };
	HWND m_hRestore{ nullptr };
	HWND m_hPurge{ nullptr };
	HWND m_hClose{ nullptr };
	HFONT m_hFont{ nullptr };
	UINT m_nDpi{ USER_DEFAULT_SCREEN_DPI };
	bool m_bModal{ false };
};
