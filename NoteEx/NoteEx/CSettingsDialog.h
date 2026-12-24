#pragma once

// 원본 ui/settings_dialog.py 의 SettingsDialog 이식이다. 응용 객체 없이 시험이 띄울 수 있도록
// 저장·정책·폴더 선택·알림은 전부 주입한다(원본의 QSettings·DataPolicySettingsStore 자리).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "CChangeBus.h"
#include "CThreadModalGuard.h"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pynote::platform { class C_WIN32_DEVICE_SETTINGS; }
namespace pynote::core::storage { class C_DATABASE; }
struct IShellItem;

namespace pynote::shell
{
	// QSpinBox/QDoubleSpinBox 의 범위·단계·소수 자릿수다. nDecimals 0 은 정수 칸이다.
	struct S_NUMERIC_SPEC
	{
		double dMinimum;
		double dMaximum;
		double dStep;
		int    nDecimals;
	};

	enum class E_NUMERIC_INPUT { Invalid, Intermediate, Acceptable };

	// Qt 검증기의 3상태 판정이다. Acceptable 일 때만 *_pValue 를 채운다.
	// CEILING: 소수점 '.'·자릿수 구분 ',' 고정(원본은 시스템 로캘) - ko/en 밖의 로캘이 필요해지면
	// GetLocaleInfoEx 로 두 문자를 읽어 넘긴다.
	E_NUMERIC_INPUT ValidateNumericText(
		std::wstring_view _sText, const S_NUMERIC_SPEC& _Spec, double* _pValue);
	// 원본 setValue 와 같다 - 표시 자릿수로 반올림한 뒤 범위로 자른다.
	double BoundNumericValue(double _dValue, const S_NUMERIC_SPEC& _Spec);
	std::wstring FormatNumericValue(double _dValue, const S_NUMERIC_SPEC& _Spec);

	enum class E_SETTINGS_CONTROL
	{
		TimeFormat,
		TimeZone,
		FontFamily,
		FontSize,
		LineSpacing,
		DraftIdleSeconds,
		PreviewLines,
		MultiSelection,
		BackupLocation,
		BackupBrowse,
		BackupInterval,
		TrashRetentionDays,
		Save,
		Cancel,
		Count,
	};

	struct S_SETTINGS_DIALOG_PORTS
	{
		// 데이터 정책 읽기·쓰기(원본 policy_store). 둘 다 필수다.
		std::function<std::optional<S_DATA_POLICY>()> LoadPolicy;
		std::function<bool(const S_DATA_POLICY&)> SavePolicy;
		// 모달 폴더 선택. 기본값이 없다 - 비어 있으면 찾아보기는 아무 일도 하지 않는다.
		std::function<std::optional<std::wstring>(HWND, const std::wstring&)> PickFolder;
		// 비우면 GDI 글꼴 열거와 시스템 메시지 글꼴을 쓴다.
		std::function<std::vector<std::wstring>()> ListFontFamilies;
		std::function<std::wstring()> DefaultFontFamily;
		// 원본 settings_applied 신호. 저장이 끝난 뒤, 창이 닫히기 전에 한 번 부른다.
		std::function<void()> SettingsApplied;
		// 원본에서 예외로 새던 실패의 기록처다.
		std::function<void(const std::wstring&)> ReportError;
		// 정책 저장이 실패한 사유(UTF-8). 원본에서는 예외 메시지에 실려 온다. 비어 있어도 된다.
		std::function<std::string()> PolicyError;
		// 입력 칸에 IME 조합이 남아 있는지. 비우면 IMM 에 묻는다.
		std::function<bool(HWND)> IsComposing;
	};

	// 원본 DataPolicySettingsStore 를 열린 DB 에 결속한다. _Database 는 대화상자보다 오래 살아야 한다.
	void BindDataPolicy(S_SETTINGS_DIALOG_PORTS& _Ports, pynote::core::storage::C_DATABASE& _Database);

	// 응용이 PickFolder 에 넣을 실제 폴더 선택기다(COM STA 필요).
	std::optional<std::wstring> PickBackupFolder(HWND _hOwner, const std::wstring& _sStart);
	// 선택기의 시작 폴더 항목. 저장값의 '/' 구분자는 셸이 해석하지 못해 '\' 로 바꿔 넘긴다.
	HRESULT CreateFolderItem(const std::wstring& _sPath, IShellItem** _ppItem);
}

class C_SETTINGS_DIALOG final
{
public:
	C_SETTINGS_DIALOG(pynote::platform::C_WIN32_DEVICE_SETTINGS& _Settings,
		pynote::shell::S_SETTINGS_DIALOG_PORTS _Ports);
	~C_SETTINGS_DIALOG();
	C_SETTINGS_DIALOG(const C_SETTINGS_DIALOG&) = delete;
	C_SETTINGS_DIALOG& operator=(const C_SETTINGS_DIALOG&) = delete;

	// 창을 만들고 현재 값을 읽어 보여 준다. 정책을 읽지 못하면 창을 남기지 않고 false 다.
	bool Open(HINSTANCE _hInstance, HWND _hOwner);
	// 원본 exec() - 응용의 다른 창을 모두 막고 닫힐 때까지 메시지를 돈다. 저장으로 닫혔으면 true.
	bool RunModal(HINSTANCE _hInstance, HWND _hOwner);
	// 원본 apply_settings(). 저장에 실패하면 창을 연 채 false 다.
	bool Apply();
	// 원본 reject(). 아무것도 쓰지 않는다.
	void Cancel();

	bool IsOpen() const noexcept { return(m_hWnd != nullptr); }
	HWND Hwnd() const noexcept { return(m_hWnd); }
	HWND Control(pynote::shell::E_SETTINGS_CONTROL _eControl) const noexcept;

private:
	struct S_NUMERIC_FIELD
	{
		pynote::shell::E_SETTINGS_CONTROL eControl;
		pynote::shell::S_NUMERIC_SPEC Spec;
		HWND hEdit{ nullptr };
		HWND hSpin{ nullptr };
		double dValue{ 0.0 };
		std::wstring sText;
		DWORD nSelectionStart{ 0 };
		DWORD nSelectionEnd{ 0 };
		int nWheelRemainder{ 0 };
	};
	// 편집형 콤보의 인라인 완성 상태(원본 QCompleter 의 현재 완성 항목).
	struct S_COMBO_FIELD
	{
		HWND hCombo{ nullptr };
		HWND hEdit{ nullptr };
		int nCompletion{ -1 };
	};

	static LRESULT CALLBACK WindowProcedure(HWND, UINT, WPARAM, LPARAM);
	static LRESULT CALLBACK NumericSubclass(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
	// 콤보의 입력 칸과 백업 위치 칸이 함께 쓴다.
	static LRESULT CALLBACK TextSubclass(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
	LRESULT handle_message_(UINT, WPARAM, LPARAM);
	S_COMBO_FIELD* combo_(HWND _hEdit);
	bool composing_(HWND _hEdit) const;
	void complete_(HWND _hEdit);
	bool completion_pending_(HWND _hEdit);
	bool accept_completion_(HWND _hEdit);
	bool swallows_key_(const MSG& _Message) const;
	bool create_controls_(HINSTANCE _hInstance);
	bool load_();
	void layout_();
	void close_(bool _bAccepted);
	void browse_();
	S_NUMERIC_FIELD* field_(HWND _hEdit);
	S_NUMERIC_FIELD& field_of_(pynote::shell::E_SETTINGS_CONTROL _eControl);
	void on_numeric_update_(S_NUMERIC_FIELD& _Field);
	void commit_(S_NUMERIC_FIELD& _Field);
	void step_(S_NUMERIC_FIELD& _Field, int _nSteps);
	void set_text_(S_NUMERIC_FIELD& _Field, const std::wstring& _sText);
	std::wstring combo_text_(pynote::shell::E_SETTINGS_CONTROL _eControl) const;
	std::wstring font_family_() const;
	int scale_(int _nLogical) const noexcept;

	pynote::platform::C_WIN32_DEVICE_SETTINGS& m_Settings;
	pynote::shell::S_SETTINGS_DIALOG_PORTS m_Ports;
	HWND m_hWnd{ nullptr };
	HWND m_hOwner{ nullptr };
	HWND m_hTooltip{ nullptr };
	HWND m_Controls[static_cast<int>(pynote::shell::E_SETTINGS_CONTROL::Count)]{};
	std::vector<HWND> m_Labels;
	std::vector<HWND> m_Suffixes;
	std::vector<S_NUMERIC_FIELD> m_Fields;
	std::vector<S_COMBO_FIELD> m_Combos;
	std::optional<C_THREAD_MODAL_GUARD> m_ModalGuard;
	std::vector<std::wstring> m_FontFamilies;
	std::wstring m_sLoadedFamily;
	std::wstring m_sInitialFamilyText;
	std::string m_sSplitPolicy;
	HFONT m_hFont{ nullptr };
	UINT m_nDpi{ USER_DEFAULT_SCREEN_DPI };
	bool m_bFamilyTouched{ false };
	bool m_bSettingText{ false };
	bool m_bModal{ false };
	bool m_bAccepted{ false };
	bool m_bApplying{ false };
	bool m_bInImeMessage{ false };
};
