#pragma once

// 파이썬 원본 ui/dialogs/document_list_dialog.py 의 DocumentListDialog 와,
// ui/main_window.py _purge_document 의 확인 절차(비가역 완전 삭제)를 이식한다.

#include "CDocumentNavigator.h"

namespace pynote::core::application { class C_PURGE_SERVICE; }

namespace pynote::shell
{
	inline constexpr UINT IDC_DOCUMENT_LIST_OPEN_NEW = 2221;

	struct S_DOCUMENT_LIST_EVENTS
	{
		std::function<void(const std::string&)> DocumentOpenRequested;
		std::function<void(const std::string&)> DocumentCreated;
		std::function<void(const std::string&)> OpenInNewWindowRequested;
		std::function<void(const std::string&)> DocumentPurgeRequested;
		std::function<void(const std::string&)> DocumentStateChanged;
	};

	enum class E_DOCUMENT_PURGE_FLOW { Declined, Blocked, Failed, Purged };

	struct S_DOCUMENT_PURGE_CONTEXT
	{
		pynote::core::storage::C_DATABASE* pDatabase{ nullptr };
		pynote::core::application::C_PURGE_SERVICE* pService{ nullptr };
		S_DOCUMENT_PROMPTS Prompts;
		std::function<bool(const std::string&)> DestructivePreflight;
		// policy_store.load().trash_retention_days 다. 읽지 못하면 nullopt.
		std::function<std::optional<std::int64_t>()> RetentionDays;
		// 삭제가 커밋된 뒤의 처리(창 상태 폐기, 변경 게시)다.
		std::function<void(const std::string&)> Purged;
		std::function<void(const std::wstring&)> Log;
	};

	// 확인(기본 '아니요') -> PURGE 입력 -> 이탈 게이트 -> 삭제 순서다. 어느 단계든 거절하면
	// 저장소는 바뀌지 않는다.
	E_DOCUMENT_PURGE_FLOW RunDocumentPurge(HWND _hOwner, const std::string& _sDocumentId,
		const S_DOCUMENT_PURGE_CONTEXT& _Context);
}

class C_DOCUMENT_LIST_DIALOG final
{
public:
	C_DOCUMENT_LIST_DIALOG() = default;
	~C_DOCUMENT_LIST_DIALOG();
	C_DOCUMENT_LIST_DIALOG(const C_DOCUMENT_LIST_DIALOG&) = delete;
	C_DOCUMENT_LIST_DIALOG& operator=(const C_DOCUMENT_LIST_DIALOG&) = delete;

	// 숨긴 채 만든다. 보이는 것은 Open() 뒤다.
	bool Initialize(HINSTANCE _hInstance, HWND _hOwner,
		const pynote::shell::S_DOCUMENT_NAVIGATOR_CONTEXT& _Context,
		const pynote::shell::S_DOCUMENT_LIST_EVENTS& _Events);
	void Destroy();
	// 원본 _open_document_list: 다시 읽고 보이고 올리고 활성화한다.
	void Open();
	// 원본 accept()/reject(). 창과 상태는 남는다.
	void Hide();
	bool IsVisible() const noexcept;
	void Refresh();
	void ApplyDisplaySettings(const std::wstring& _sTimeFormat, const std::wstring& _sTimeZone);
	void RequestOpenInNewWindow();

	HWND Hwnd() const noexcept { return(m_hWnd); }
	HWND OpenNewHwnd() const noexcept { return(m_hOpenNew); }
	// 지금 Enter 를 받을 기본 단추다.
	HWND DefaultButton() const noexcept { return(m_hDefault); }
	C_DOCUMENT_NAVIGATOR& Navigator() noexcept { return(m_Navigator); }

private:
	static LRESULT CALLBACK window_procedure(HWND, UINT, WPARAM, LPARAM);
	static LRESULT CALLBACK button_procedure(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
	void on_key_(HWND _hFrom, UINT _nKey);
	void on_focus_(HWND _hFocused);
	void set_default_(HWND _hButton);
	void move_focus_(HWND _hFrom, bool _bBackward);
	bool is_push_button_(HWND _hWnd) const;
	void layout_();
	void apply_font_();
	void place_first_();

	C_DOCUMENT_NAVIGATOR m_Navigator;
	pynote::shell::S_DOCUMENT_LIST_EVENTS m_Events;
	HWND m_hWnd{ nullptr };
	HWND m_hOwner{ nullptr };
	HWND m_hOpenNew{ nullptr };
	HWND m_hFocus{ nullptr };
	HWND m_hDefault{ nullptr };
	HFONT m_hFont{ nullptr };
	UINT m_nDpi{ USER_DEFAULT_SCREEN_DPI };
	bool m_bPlaced{ false };
};
