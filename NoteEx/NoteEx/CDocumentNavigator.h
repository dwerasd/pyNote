#pragma once

// 파이썬 원본 ui/panels/document_navigator.py 의 DocumentNavigator 이식이다.
// 앱 객체 없이 시험이 그대로 띄울 수 있도록 저장소·서비스·렌더 서비스·모달 대화상자를 전부 주입받는다.

#include "pynote/core/application/document_service.h"

#include <windows.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace d2d
{
	class C_D2D_DEVICE;
	class C_D2D_TEXT;
}

namespace pynote::core::storage
{
	class C_DATABASE;
	class C_REPOSITORIES;
}

namespace pynote::shell
{
	// 내비게이터 자식 컨트롤 식별자다.
	inline constexpr UINT IDC_NAVIGATOR_SEARCH = 2201;
	inline constexpr UINT IDC_NAVIGATOR_VIEW = 2202;
	inline constexpr UINT IDC_NAVIGATOR_LIST = 2203;
	inline constexpr UINT IDC_NAVIGATOR_CLEAR = 2204;
	inline constexpr UINT IDC_NAVIGATOR_NEW = 2205;
	inline constexpr UINT IDC_NAVIGATOR_RENAME = 2206;
	inline constexpr UINT IDC_NAVIGATOR_ARCHIVE = 2207;
	inline constexpr UINT IDC_NAVIGATOR_TRASH = 2208;
	inline constexpr UINT IDC_NAVIGATOR_RESTORE = 2209;
	inline constexpr UINT IDC_NAVIGATOR_PURGE = 2210;

	enum class E_DOCUMENT_MESSAGE { Warning, Critical };

	// 모달 대화상자 실행기다. 기본값이 없다 - 비어 있으면 취소(아니요)로 본다.
	struct S_DOCUMENT_PROMPTS
	{
		// QInputDialog.getText. 취소면 nullopt 다.
		std::function<std::optional<std::wstring>(HWND _hOwner, const std::wstring& _sTitle,
			const std::wstring& _sLabel, const std::wstring& _sInitial)> InputText;
		// QMessageBox.warning(Yes|No, 기본 No). Yes 를 골랐을 때만 true 다.
		std::function<bool(HWND _hOwner, const std::wstring& _sTitle, const std::wstring& _sText)> ConfirmDefaultNo;
		std::function<void(HWND _hOwner, E_DOCUMENT_MESSAGE _eKind, const std::wstring& _sTitle,
			const std::wstring& _sText)> Message;
	};

	// 실제 대화상자를 여는 제품용 실행기다. 앱 결선만 쓴다.
	S_DOCUMENT_PROMPTS MakeWin32DocumentPrompts(HINSTANCE _hInstance);

	// 저장소의 LastError() 를 화면 문자열로 바꾼다.
	std::wstring DecodeErrorText(const std::string& _sText);

	struct S_DOCUMENT_NAVIGATOR_CONTEXT
	{
		pynote::core::storage::C_DATABASE* pDatabase{ nullptr };
		pynote::core::storage::C_REPOSITORIES* pRepositories{ nullptr };
		pynote::core::application::C_DOCUMENT_SERVICE* pService{ nullptr };
		d2d::C_D2D_DEVICE* pDevice{ nullptr };
		d2d::C_D2D_TEXT* pText{ nullptr };
		S_DOCUMENT_PROMPTS Prompts;
		// 원본 destructive_preflight. 비어 있으면 통과다.
		std::function<bool(const std::string&)> DestructivePreflight;
		std::function<void(const std::wstring&)> Log;
		std::wstring sTimeFormat{ L"yyyy-MM-dd HH:mm" };
		std::wstring sTimeZone{ L"system" };
	};

	// 원본 Signal 다섯 개다. 비어 있어도 된다.
	struct S_DOCUMENT_NAVIGATOR_EVENTS
	{
		std::function<void(const std::string&)> OpenRequested;
		std::function<void(const std::string&)> Created;
		std::function<void(const std::string&)> StateChanged;
		std::function<void()> DocumentsChanged;
		std::function<void(const std::string&)> PurgeRequested;
	};

	// 내비게이터를 담는 창이 키와 초점을 받는 자리다. Qt 의 대화상자 키 처리(Enter 기본 단추,
	// Escape 닫기, Tab 순환)는 창 수준 동작이라 여기로 넘긴다.
	struct S_DOCUMENT_NAVIGATOR_HOST
	{
		std::function<void(HWND _hFrom, UINT _nKey)> Key;
		std::function<void(HWND _hFocused)> Focus;
	};

	// 원본 명령이 던지는 예외의 대응이다. eSeverity 와 sMessage 는 원본 _show_write_error 가
	// 보여 주는 등급과 str(error) 다.
	struct S_DOCUMENT_OUTCOME
	{
		bool bOk{ false };
		E_DOCUMENT_MESSAGE eSeverity{ E_DOCUMENT_MESSAGE::Critical };
		std::wstring sMessage;
		pynote::core::domain::S_DOCUMENT Document;
	};
}

class C_DOCUMENT_NAVIGATOR final
{
public:
	C_DOCUMENT_NAVIGATOR();
	~C_DOCUMENT_NAVIGATOR();
	C_DOCUMENT_NAVIGATOR(const C_DOCUMENT_NAVIGATOR&) = delete;
	C_DOCUMENT_NAVIGATOR& operator=(const C_DOCUMENT_NAVIGATOR&) = delete;

	bool Initialize(HINSTANCE _hInstance, HWND _hParent,
		const pynote::shell::S_DOCUMENT_NAVIGATOR_CONTEXT& _Context,
		const pynote::shell::S_DOCUMENT_NAVIGATOR_EVENTS& _Events,
		const pynote::shell::S_DOCUMENT_NAVIGATOR_HOST& _Host = {});
	void Destroy();
	void UpdateDpi();

	HWND Hwnd() const noexcept;
	HWND SearchHwnd() const noexcept;
	HWND ViewHwnd() const noexcept;
	HWND ListHwnd() const noexcept;
	HWND TooltipHwnd() const noexcept;
	HWND ControlHwnd(UINT _nId) const noexcept;
	// 원본 탭 순서(검색, 보기, 목록, 보이는 단추들)다.
	std::vector<HWND> TabStops() const;
	int MinimumWidthPx() const noexcept;

	pynote::core::application::E_DOCUMENT_VIEW CurrentView() const noexcept;
	void SetView(pynote::core::application::E_DOCUMENT_VIEW _eView);
	std::optional<std::string> CurrentDocumentId() const;
	std::vector<std::string> VisibleDocumentIds() const;
	std::optional<pynote::core::application::S_DOCUMENT_SUMMARY> Summary(const std::string& _sDocumentId) const;
	std::wstring ItemText(std::size_t _nRow) const;
	void ApplyDisplaySettings(const std::wstring& _sTimeFormat, const std::wstring& _sTimeZone);
	bool Refresh();

	pynote::shell::S_DOCUMENT_OUTCOME CreateDocument(const std::optional<std::wstring>& _sTitle = std::nullopt);
	pynote::shell::S_DOCUMENT_OUTCOME RenameDocument(const std::string& _sDocumentId, const std::wstring& _sTitle);
	pynote::shell::S_DOCUMENT_OUTCOME ArchiveDocument(const std::string& _sDocumentId);
	pynote::shell::S_DOCUMENT_OUTCOME TrashDocument(const std::string& _sDocumentId);
	pynote::shell::S_DOCUMENT_OUTCOME RestoreDocument(const std::string& _sDocumentId);
	pynote::shell::S_DOCUMENT_OUTCOME UnarchiveDocument(const std::string& _sDocumentId);

	// 목록 활성화(Enter). 현재 항목이 없으면 false 다.
	bool ActivateCurrent();
	// 단추 핸들이면 그 명령을 실행하고 true 다.
	bool InvokeButton(HWND _hButton);

private:
	struct S_STATE;
	std::unique_ptr<S_STATE> m_pState;
};
