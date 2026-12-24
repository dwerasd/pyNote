#pragma once

// 편집면 위의 찾기·바꾸기 막대(W5 S3 [W5-find-view]). 원본 대조 정본은
// editor/card_editor.py 의 FindReplaceBar 다. 표준 컨트롤이 스스로 그린다.

#include <atlbase.h>
#include <atlapp.h>
#include <atlwin.h>

#include <commctrl.h>

#include <functional>
#include <string>

class C_TEXT_EDITOR;

class C_FIND_BAR final : public CWindowImpl<C_FIND_BAR>
{
public:
	DECLARE_WND_CLASS_EX(L"NoteExFindBar", CS_HREDRAW | CS_VREDRAW, COLOR_BTNFACE)

	// 막대 안의 컨트롤 번호다. 입력 두 개의 번호는 Init 의 인자가 정한다.
	enum E_CONTROL : UINT
	{
		CONTROL_CASE = 1,
		CONTROL_PREVIOUS,
		CONTROL_NEXT,
		CONTROL_REPLACE,
		CONTROL_REPLACE_ALL,
		CONTROL_CLOSE,
	};

	C_FIND_BAR() = default;
	~C_FIND_BAR();
	C_FIND_BAR(const C_FIND_BAR&) = delete;
	C_FIND_BAR& operator=(const C_FIND_BAR&) = delete;

	// 숨긴 막대를 만들고 편집면의 찾기 명령을 받는다. 편집면 객체는 막대보다 오래 살아야 한다.
	bool Init(HWND _hParent, C_TEXT_EDITOR& _Editor, UINT _nFindId, UINT _nReplaceId);
	// 막대가 나타나거나 닫혀 바깥 배치를 다시 잡아야 할 때 부른다.
	void SetLayoutHandler(std::function<void()> _Handler);

	// 원본 show_find: 막대를 보이고 찾기 입력에 포커스를 두고 전체 선택한다.
	void ShowFind(bool _bReplace);
	// 찾을 말이 비어 있으면 찾기 막대를 연다(원본 _find).
	bool FindNext();
	bool FindPrevious();
	bool IsShown() const;
	// 지금 DPI 의 막대 높이(px).
	int PreferredHeight() const;
	// 막대 컨트롤과 같은 글꼴(지금 DPI)이다. 편집면 아래 줄이 함께 쓴다. 막대가 주인이다.
	HFONT Font() { if (this->m_hWnd && this->IsWindow()) { this->ensure_font_(); } return(m_hFont); }
	HWND FindHwnd() const noexcept { return(m_hFind); }
	HWND ReplaceHwnd() const noexcept { return(m_hReplace); }

	BEGIN_MSG_MAP(C_FIND_BAR)
		MESSAGE_HANDLER(WM_SIZE, OnSize)
		MESSAGE_HANDLER(WM_COMMAND, OnCommand)
		MESSAGE_HANDLER(WM_CTLCOLORSTATIC, OnColorStatic)
		MESSAGE_HANDLER(WM_DPICHANGED_AFTERPARENT, OnDpiChangedAfterParent)
	END_MSG_MAP()

private:
	LRESULT OnSize(UINT, WPARAM, LPARAM, BOOL&);
	LRESULT OnCommand(UINT, WPARAM _wParam, LPARAM, BOOL& _bHandled);
	LRESULT OnColorStatic(UINT, WPARAM _wParam, LPARAM, BOOL&);
	LRESULT OnDpiChangedAfterParent(UINT, WPARAM, LPARAM, BOOL&);

	static LRESULT CALLBACK ChildProc(HWND _hWnd, UINT _nMessage, WPARAM _wParam, LPARAM _lParam,
		UINT_PTR _nSubclass, DWORD_PTR _nData);

	bool find_(bool _bBackwards);
	void close_();
	bool case_sensitive_() const;
	void arrange_();
	void ensure_font_();
	void update_hints_();
	void move_focus_(HWND _hFrom, bool _bBackwards);

	C_TEXT_EDITOR* m_pEditor{ nullptr };
	std::function<void()> m_Layout;
	HWND m_hFind{};
	HWND m_hReplace{};
	HWND m_hFindHint{};
	HWND m_hReplaceHint{};
	HWND m_hCase{};
	HWND m_hPrevious{};
	HWND m_hNext{};
	HWND m_hReplaceButton{};
	HWND m_hReplaceAll{};
	HWND m_hClose{};
	// 닫기 단추가 포커스를 받기 직전의 창이다. 원본의 닫기 단추는 눌러도 포커스를 뺏지 않는다.
	HWND m_hBeforeClose{};
	HFONT m_hFont{};
	UINT m_nFontDpi{ 0 };
	bool m_bReplaceMode{ false };
};
