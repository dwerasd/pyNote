#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CSettingsDialog.h"

#include "pynote/core/storage/data_policy_store.h"
#include "pynote/platform/win32_device_settings.h"

#include <commctrl.h>
#include <shobjidl_core.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <set>

#pragma comment(lib, "comctl32")
#pragma comment(lib, "ole32")
#pragma comment(lib, "shell32")
#pragma comment(lib, "gdi32")

namespace
{
	using pynote::shell::E_SETTINGS_CONTROL;
	using pynote::shell::S_NUMERIC_SPEC;

	constexpr wchar_t SETTINGS_CLASS[] = L"NoteExSettingsDialog";
	constexpr int CONTROL_ID_BASE = 2200;
	constexpr UINT_PTR NUMERIC_SUBCLASS_ID = 1;

	// 원본 QFormLayout 의 행 순서다. 색인은 m_Labels 와 같다.
	constexpr const wchar_t* ROW_LABELS[] = {
		L"시간 표시 형식", L"시간대", L"글꼴", L"글자 크기", L"줄 간격", L"초안 보호 유휴 시간",
		L"카드 미리보기 줄 수", L"카드 다중 선택", L"백업 위치", L"백업 주기", L"휴지통 보존 기간",
	};
	constexpr int ROW_COUNT = static_cast<int>(sizeof(ROW_LABELS) / sizeof(ROW_LABELS[0]));

	constexpr S_NUMERIC_SPEC FONT_SIZE_SPEC{ 8.0, 72.0, 1.0, 0 };
	constexpr S_NUMERIC_SPEC LINE_SPACING_SPEC{ 0.8, 3.0, 0.1, 2 };
	constexpr S_NUMERIC_SPEC DRAFT_IDLE_SPEC{ 0.1, 60.0, 0.5, 2 };
	constexpr S_NUMERIC_SPEC PREVIEW_LINES_SPEC{ 1.0, 100.0, 1.0, 0 };
	constexpr S_NUMERIC_SPEC BACKUP_INTERVAL_SPEC{ 0.25, 24.0 * 365.0, 1.0, 2 };
	constexpr S_NUMERIC_SPEC TRASH_RETENTION_SPEC{ 0.0, 3650.0, 1.0, 0 };

	// 논리 좌표(96 DPI).
	constexpr int DIALOG_WIDTH = 520;
	constexpr int MARGIN = 11;
	constexpr int ROW_HEIGHT = 24;
	constexpr int ROW_SPACING = 6;
	constexpr int COLUMN_GAP = 10;
	constexpr int SPIN_WIDTH = 18;
	constexpr int SUFFIX_WIDTH = 34;
	constexpr int BROWSE_WIDTH = 92;
	constexpr int BUTTON_WIDTH = 80;
	constexpr int BUTTON_HEIGHT = 26;
	constexpr int DIALOG_HEIGHT = MARGIN + ROW_COUNT * ROW_HEIGHT + (ROW_COUNT - 1) * ROW_SPACING
		+ 2 * ROW_SPACING + BUTTON_HEIGHT + MARGIN;

	bool same_text(const std::wstring& _sLeft, const std::wstring& _sRight)
	{
		return(::CompareStringOrdinal(_sLeft.c_str(), static_cast<int>(_sLeft.size()),
			_sRight.c_str(), static_cast<int>(_sRight.size()), TRUE) == CSTR_EQUAL);
	}

	std::wstring window_text(HWND _hWnd)
	{
		const int nLength = ::GetWindowTextLengthW(_hWnd);
		if (nLength <= 0) { return(std::wstring()); }
		std::wstring sText(static_cast<std::size_t>(nLength) + 1, L'\0');
		sText.resize(static_cast<std::size_t>(::GetWindowTextW(_hWnd, sText.data(), nLength + 1)));
		return(sText);
	}

	// Python str.strip() 의 공백 집합이다.
	bool python_space(wchar_t _ch)
	{
		return((_ch >= 0x0009 && _ch <= 0x000d) || (_ch >= 0x001c && _ch <= 0x0020) ||
			_ch == 0x0085 || _ch == 0x00a0 || _ch == 0x1680 || (_ch >= 0x2000 && _ch <= 0x200a) ||
			_ch == 0x2028 || _ch == 0x2029 || _ch == 0x202f || _ch == 0x205f || _ch == 0x3000);
	}

	std::wstring python_strip(const std::wstring& _sText)
	{
		std::size_t nBegin = 0;
		std::size_t nEnd = _sText.size();
		while (nBegin < nEnd && python_space(_sText[nBegin])) { ++nBegin; }
		while (nEnd > nBegin && python_space(_sText[nEnd - 1])) { --nEnd; }
		return(_sText.substr(nBegin, nEnd - nBegin));
	}

	int CALLBACK collect_family(const LOGFONTW* _pFont, const TEXTMETRICW*, DWORD, LPARAM _lParam)
	{
		// '@' 로 시작하는 이름은 세로쓰기 변형이라 원본 목록에 없다.
		if (_pFont->lfFaceName[0] != L'@')
		{
			reinterpret_cast<std::set<std::wstring>*>(_lParam)->insert(_pFont->lfFaceName);
		}
		return(1);
	}

	std::vector<std::wstring> installed_families()
	{
		std::set<std::wstring> Families;
		LOGFONTW Filter{};
		Filter.lfCharSet = DEFAULT_CHARSET;
		const HDC hDc = ::GetDC(nullptr);
		if (hDc)
		{
			::EnumFontFamiliesExW(hDc, &Filter, &collect_family, reinterpret_cast<LPARAM>(&Families), 0);
			::ReleaseDC(nullptr, hDc);
		}
		std::vector<std::wstring> Result(Families.begin(), Families.end());
		std::sort(Result.begin(), Result.end(), [](const std::wstring& _a, const std::wstring& _b) {
			return(::CompareStringOrdinal(_a.c_str(), -1, _b.c_str(), -1, TRUE) == CSTR_LESS_THAN);
		});
		return(Result);
	}

	bool message_font(UINT _nDpi, LOGFONTW* _pFont)
	{
		NONCLIENTMETRICSW Metrics{};
		Metrics.cbSize = sizeof(Metrics);
		if (!::SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(Metrics), &Metrics, 0, _nDpi))
		{
			return(false);
		}
		*_pFont = Metrics.lfMessageFont;
		return(true);
	}
}

namespace pynote::shell
{
	E_NUMERIC_INPUT ValidateNumericText(
		std::wstring_view _sText, const S_NUMERIC_SPEC& _Spec, double* _pValue)
	{
		while (!_sText.empty() && std::iswspace(_sText.front())) { _sText.remove_prefix(1); }
		while (!_sText.empty() && std::iswspace(_sText.back())) { _sText.remove_suffix(1); }
		if (_sText.empty()) { return(E_NUMERIC_INPUT::Intermediate); }
		if (_sText == L"+") { return(E_NUMERIC_INPUT::Intermediate); }
		if (_sText.front() == L'+') { _sText.remove_prefix(1); }

		// 자릿수 구분 ',' 은 범위가 1000 에 닿을 때만 받고, 그때는 정수부에서 겹치지만 않으면
		// 무시한다(Qt 실측 - "1,0" 은 10 이고 8~72 칸에서는 거절이다).
		const bool bGrouped = _Spec.dMaximum >= 1000.0 || _Spec.dMinimum <= -1000.0;
		std::string sNumber;
		bool bPoint = false;
		bool bDigit = false;
		int nFraction = 0;
		wchar_t chPrevious = L'\0';
		for (const wchar_t ch : _sText)
		{
			if (ch >= L'0' && ch <= L'9')
			{
				if (bPoint && ++nFraction > _Spec.nDecimals) { return(E_NUMERIC_INPUT::Invalid); }
				bDigit = true;
				sNumber.push_back(static_cast<char>(ch));
			}
			else if (ch == L'.' && !bPoint && _Spec.nDecimals > 0)
			{
				bPoint = true;
				sNumber.push_back('.');
			}
			else if (ch != L',' || !bGrouped || bPoint || chPrevious == L',' ||
				(chPrevious == L'\0' && _Spec.nDecimals > 0))
			{
				return(E_NUMERIC_INPUT::Invalid);
			}
			chPrevious = ch;
		}
		if (!bDigit) { return(bPoint ? E_NUMERIC_INPUT::Intermediate : E_NUMERIC_INPUT::Invalid); }

		const double dValue = std::strtod(sNumber.c_str(), nullptr);
		if (dValue > _Spec.dMaximum) { return(E_NUMERIC_INPUT::Invalid); }
		if (dValue < _Spec.dMinimum) { return(E_NUMERIC_INPUT::Intermediate); }
		if (_pValue) { *_pValue = dValue; }
		return(E_NUMERIC_INPUT::Acceptable);
	}

	std::wstring FormatNumericValue(double _dValue, const S_NUMERIC_SPEC& _Spec)
	{
		wchar_t Buffer[64]{};
		::swprintf_s(Buffer, L"%.*f", _Spec.nDecimals, _dValue);
		return(Buffer);
	}

	double BoundNumericValue(double _dValue, const S_NUMERIC_SPEC& _Spec)
	{
		if (std::isnan(_dValue)) { return(_Spec.dMinimum); }
		// printf 의 반올림은 원본(Qt)의 'f' 형식 반올림과 같은 정확 반올림이다.
		char Buffer[400]{};
		std::snprintf(Buffer, sizeof(Buffer), "%.*f", _Spec.nDecimals, _dValue);
		return(std::clamp(std::strtod(Buffer, nullptr), _Spec.dMinimum, _Spec.dMaximum));
	}

	void BindDataPolicy(S_SETTINGS_DIALOG_PORTS& _Ports, pynote::core::storage::C_DATABASE& _Database)
	{
		_Ports.LoadPolicy = [&_Database]() { return(LoadDataPolicy(_Database)); };
		_Ports.SavePolicy = [&_Database](const S_DATA_POLICY& _Policy) {
			const pynote::core::storage::S_DATA_POLICY_UPDATE Update{ _Policy.nDraftIdleMs,
				_Policy.sSplitPolicy, _Policy.nPreviewLines, _Policy.dBackupIntervalHours,
				_Policy.nTrashRetentionDays };
			const auto nNowUs = std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::system_clock::now().time_since_epoch()).count();
			return(pynote::core::storage::SaveDataPolicy(_Database, Update, nNowUs));
		};
	}

	std::optional<std::wstring> PickBackupFolder(HWND _hOwner, const std::wstring& _sStart)
	{
		IFileOpenDialog* pDialog = nullptr;
		if (FAILED(::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(&pDialog))))
		{
			return(std::nullopt);
		}
		std::optional<std::wstring> Result;
		FILEOPENDIALOGOPTIONS nOptions = 0;
		pDialog->GetOptions(&nOptions);
		pDialog->SetOptions(nOptions | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
		pDialog->SetTitle(L"백업 위치");
		IShellItem* pStart = nullptr;
		if (SUCCEEDED(::SHCreateItemFromParsingName(_sStart.c_str(), nullptr, IID_PPV_ARGS(&pStart))))
		{
			pDialog->SetFolder(pStart);
			pStart->Release();
		}
		IShellItem* pItem = nullptr;
		if (SUCCEEDED(pDialog->Show(_hOwner)) && SUCCEEDED(pDialog->GetResult(&pItem)))
		{
			PWSTR pszPath = nullptr;
			if (SUCCEEDED(pItem->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)))
			{
				Result = std::wstring(pszPath);
				::CoTaskMemFree(pszPath);
			}
			pItem->Release();
		}
		pDialog->Release();
		return(Result);
	}
}

C_SETTINGS_DIALOG::C_SETTINGS_DIALOG(pynote::platform::C_WIN32_DEVICE_SETTINGS& _Settings,
	pynote::shell::S_SETTINGS_DIALOG_PORTS _Ports)
	: m_Settings(_Settings), m_Ports(std::move(_Ports))
{
}

C_SETTINGS_DIALOG::~C_SETTINGS_DIALOG()
{
	if (m_hWnd) { this->close_(false); }
	if (m_hFont) { ::DeleteObject(m_hFont); }
}

bool C_SETTINGS_DIALOG::Open(HINSTANCE _hInstance, HWND _hOwner)
{
	if (m_hWnd) { return(true); }
	INITCOMMONCONTROLSEX Controls{ sizeof(Controls), ICC_UPDOWN_CLASS | ICC_WIN95_CLASSES };
	::InitCommonControlsEx(&Controls);
	WNDCLASSEXW Class{};
	Class.cbSize = sizeof(Class);
	Class.hInstance = _hInstance;
	Class.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
	Class.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
	Class.lpfnWndProc = &C_SETTINGS_DIALOG::WindowProcedure;
	Class.lpszClassName = SETTINGS_CLASS;
	if (!::RegisterClassExW(&Class) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) { return(false); }

	m_hOwner = _hOwner;
	m_bAccepted = false;
	m_bFamilyTouched = false;
	if (!::CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT, SETTINGS_CLASS, L"설정",
		WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
		DIALOG_WIDTH, DIALOG_HEIGHT, _hOwner, nullptr, _hInstance, this))
	{
		return(false);
	}
	m_nDpi = ::GetDpiForWindow(m_hWnd);
	if (!this->create_controls_(_hInstance) || !this->load_())
	{
		this->close_(false);
		return(false);
	}

	RECT Frame{ 0, 0, this->scale_(DIALOG_WIDTH), this->scale_(DIALOG_HEIGHT) };
	::AdjustWindowRectExForDpi(&Frame, static_cast<DWORD>(::GetWindowLongW(m_hWnd, GWL_STYLE)), FALSE,
		static_cast<DWORD>(::GetWindowLongW(m_hWnd, GWL_EXSTYLE)), m_nDpi);
	const int nWidth = Frame.right - Frame.left;
	const int nHeight = Frame.bottom - Frame.top;
	RECT Owner{};
	UINT nFlags = SWP_NOZORDER | SWP_NOACTIVATE;
	if (_hOwner && ::GetWindowRect(_hOwner, &Owner))
	{
		::SetWindowPos(m_hWnd, nullptr, Owner.left + (Owner.right - Owner.left - nWidth) / 2,
			Owner.top + (Owner.bottom - Owner.top - nHeight) / 2, nWidth, nHeight, nFlags);
	}
	else { ::SetWindowPos(m_hWnd, nullptr, 0, 0, nWidth, nHeight, nFlags | SWP_NOMOVE); }
	this->layout_();
	::ShowWindow(m_hWnd, SW_SHOW);
	::SetFocus(this->Control(E_SETTINGS_CONTROL::TimeFormat));
	return(true);
}

bool C_SETTINGS_DIALOG::RunModal(HINSTANCE _hInstance, HWND _hOwner)
{
	if (!this->Open(_hInstance, _hOwner)) { return(false); }
	const bool bWasEnabled = _hOwner && ::IsWindowEnabled(_hOwner);
	m_bModal = true;
	if (bWasEnabled) { ::EnableWindow(_hOwner, FALSE); }
	MSG Message{};
	while (m_hWnd)
	{
		const BOOL nResult = ::GetMessageW(&Message, nullptr, 0, 0);
		if (nResult <= 0)
		{
			if (nResult == 0) { ::PostQuitMessage(static_cast<int>(Message.wParam)); }
			break;
		}
		if (!::IsDialogMessageW(m_hWnd, &Message))
		{
			::TranslateMessage(&Message);
			::DispatchMessageW(&Message);
		}
	}
	if (m_hWnd) { this->close_(false); }
	m_bModal = false;
	if (bWasEnabled && ::IsWindow(_hOwner)) { ::EnableWindow(_hOwner, TRUE); }
	return(m_bAccepted);
}

bool C_SETTINGS_DIALOG::Apply()
{
	// 저장 알림 콜백이 다시 들어오면 두 번 저장한다.
	if (!m_hWnd || m_bApplying) { return(false); }
	for (auto& Field : m_Fields) { this->commit_(Field); }
	const auto report = [this](const wchar_t* _pszMessage) {
		if (m_Ports.ReportError) { m_Ports.ReportError(_pszMessage); }
	};
	m_bApplying = true;

	const bool bStored =
		m_Settings.SetString("display/time_format", this->combo_text_(E_SETTINGS_CONTROL::TimeFormat)) &&
		m_Settings.SetString("display/timezone", this->combo_text_(E_SETTINGS_CONTROL::TimeZone)) &&
		m_Settings.SetString("editor/font_family", this->font_family_()) &&
		m_Settings.SetDouble("editor/line_spacing",
			this->field_of_(E_SETTINGS_CONTROL::LineSpacing).dValue) &&
		m_Settings.SetString("backup/location",
			python_strip(window_text(this->Control(E_SETTINGS_CONTROL::BackupLocation))));
	if (!bStored)
	{
		report(L"설정을 저장하지 못했습니다.");
		m_bApplying = false;
		return(false);
	}
	m_Settings.SetInt("editor/font_size",
		static_cast<int>(this->field_of_(E_SETTINGS_CONTROL::FontSize).dValue));
	m_Settings.SetBool("cards/multi_selection_enabled",
		::SendMessageW(this->Control(E_SETTINGS_CONTROL::MultiSelection), BM_GETCHECK, 0, 0) == BST_CHECKED);

	pynote::shell::S_DATA_POLICY Policy;
	Policy.nDraftIdleMs = std::llround(this->field_of_(E_SETTINGS_CONTROL::DraftIdleSeconds).dValue * 1000.0);
	Policy.sSplitPolicy = m_sSplitPolicy;
	Policy.nPreviewLines = static_cast<std::int64_t>(this->field_of_(E_SETTINGS_CONTROL::PreviewLines).dValue);
	Policy.dBackupIntervalHours = this->field_of_(E_SETTINGS_CONTROL::BackupInterval).dValue;
	Policy.nTrashRetentionDays =
		static_cast<std::int64_t>(this->field_of_(E_SETTINGS_CONTROL::TrashRetentionDays).dValue);
	const bool bSaved = m_Ports.SavePolicy && m_Ports.SavePolicy(Policy);
	// 정책 저장이 실패해도 장치 값은 남긴다 - 원본 QSettings.setValue 는 예외 뒤에도 지연 기록된다.
	const bool bSynced = m_Settings.Sync();
	if (!bSaved || !bSynced)
	{
		report(bSaved ? L"설정을 저장하지 못했습니다." : L"데이터 정책을 저장하지 못했습니다.");
		m_bApplying = false;
		return(false);
	}
	if (m_Ports.SettingsApplied) { m_Ports.SettingsApplied(); }
	m_bApplying = false;
	if (m_hWnd) { this->close_(true); }
	return(true);
}

void C_SETTINGS_DIALOG::Cancel()
{
	if (m_hWnd) { this->close_(false); }
}

HWND C_SETTINGS_DIALOG::Control(E_SETTINGS_CONTROL _eControl) const noexcept
{
	const int nIndex = static_cast<int>(_eControl);
	if (nIndex < 0 || nIndex >= static_cast<int>(E_SETTINGS_CONTROL::Count)) { return(nullptr); }
	return(m_Controls[nIndex]);
}

void C_SETTINGS_DIALOG::close_(bool _bAccepted)
{
	m_bAccepted = _bAccepted;
	// 창을 없애기 전에 소유 창을 되살려야 활성화가 다른 프로그램으로 넘어가지 않는다.
	if (m_bModal && ::IsWindow(m_hOwner)) { ::EnableWindow(m_hOwner, TRUE); }
	if (m_hWnd) { ::DestroyWindow(m_hWnd); }
}

int C_SETTINGS_DIALOG::scale_(int _nLogical) const noexcept
{
	return(::MulDiv(_nLogical, static_cast<int>(m_nDpi), USER_DEFAULT_SCREEN_DPI));
}

bool C_SETTINGS_DIALOG::create_controls_(HINSTANCE _hInstance)
{
	const auto make = [this, _hInstance](const wchar_t* _pszClass, const wchar_t* _pszText,
		DWORD _nStyle, DWORD _nExStyle, int _nId, int _nHeight) {
		return(::CreateWindowExW(_nExStyle, _pszClass, _pszText, WS_CHILD | WS_VISIBLE | _nStyle,
			0, 0, this->scale_(100), this->scale_(_nHeight), m_hWnd,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(_nId)), _hInstance, nullptr));
	};
	const auto place = [this, &make](E_SETTINGS_CONTROL _eControl, const wchar_t* _pszClass,
		const wchar_t* _pszText, DWORD _nStyle, DWORD _nExStyle, int _nHeight, int _nId = 0) {
		const int nIndex = static_cast<int>(_eControl);
		m_Controls[nIndex] = make(_pszClass, _pszText, _nStyle | WS_TABSTOP, _nExStyle,
			_nId ? _nId : CONTROL_ID_BASE + nIndex, _nHeight);
	};
	const auto numeric = [this, &make, &place](E_SETTINGS_CONTROL _eControl, const S_NUMERIC_SPEC& _Spec) {
		place(_eControl, L"EDIT", L"", ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, ROW_HEIGHT);
		S_NUMERIC_FIELD Field{ _eControl, _Spec };
		Field.hEdit = this->Control(_eControl);
		Field.hSpin = make(UPDOWN_CLASSW, L"", 0, 0, 0, ROW_HEIGHT);
		::SendMessageW(Field.hSpin, UDM_SETRANGE32, static_cast<WPARAM>(-10000), 10000);
		::SendMessageW(Field.hSpin, UDM_SETPOS32, 0, 0);
		::SetWindowSubclass(Field.hEdit, &C_SETTINGS_DIALOG::NumericSubclass, NUMERIC_SUBCLASS_ID,
			reinterpret_cast<DWORD_PTR>(this));
		m_Fields.push_back(std::move(Field));
	};
	const auto suffix = [this, &make](const wchar_t* _pszText) {
		m_Suffixes.push_back(make(L"STATIC", _pszText, SS_LEFT | SS_CENTERIMAGE, 0, 0, ROW_HEIGHT));
	};

	m_Labels.clear();
	m_Suffixes.clear();
	m_Fields.clear();
	// 탭 순서가 원본과 같도록 행 순서대로 만든다.
	for (int nRow = 0; nRow < ROW_COUNT; ++nRow)
	{
		m_Labels.push_back(make(L"STATIC", ROW_LABELS[nRow], SS_LEFT | SS_CENTERIMAGE, 0, 0, ROW_HEIGHT));
		constexpr DWORD COMBO = CBS_DROPDOWN | CBS_AUTOHSCROLL | WS_VSCROLL;
		switch (nRow)
		{
		case 0: place(E_SETTINGS_CONTROL::TimeFormat, L"COMBOBOX", L"", COMBO, 0, 8 * ROW_HEIGHT); break;
		case 1: place(E_SETTINGS_CONTROL::TimeZone, L"COMBOBOX", L"", COMBO, 0, 8 * ROW_HEIGHT); break;
		case 2: place(E_SETTINGS_CONTROL::FontFamily, L"COMBOBOX", L"", COMBO, 0, 14 * ROW_HEIGHT); break;
		case 3: numeric(E_SETTINGS_CONTROL::FontSize, FONT_SIZE_SPEC); break;
		case 4: numeric(E_SETTINGS_CONTROL::LineSpacing, LINE_SPACING_SPEC); break;
		case 5: numeric(E_SETTINGS_CONTROL::DraftIdleSeconds, DRAFT_IDLE_SPEC); break;
		case 6: numeric(E_SETTINGS_CONTROL::PreviewLines, PREVIEW_LINES_SPEC); break;
		case 7:
			place(E_SETTINGS_CONTROL::MultiSelection, L"BUTTON", L"여러 카드를 함께 선택",
				BS_AUTOCHECKBOX, 0, ROW_HEIGHT);
			break;
		case 8:
			place(E_SETTINGS_CONTROL::BackupLocation, L"EDIT", L"", ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, ROW_HEIGHT);
			place(E_SETTINGS_CONTROL::BackupBrowse, L"BUTTON", L"찾아보기…", BS_PUSHBUTTON, 0, ROW_HEIGHT);
			break;
		case 9: numeric(E_SETTINGS_CONTROL::BackupInterval, BACKUP_INTERVAL_SPEC); suffix(L"시간"); break;
		default: numeric(E_SETTINGS_CONTROL::TrashRetentionDays, TRASH_RETENTION_SPEC); suffix(L"일"); break;
		}
	}
	place(E_SETTINGS_CONTROL::Save, L"BUTTON", L"저장", BS_DEFPUSHBUTTON, 0, BUTTON_HEIGHT, IDOK);
	// 원본은 번역기를 싣지 않아 표준 취소 단추가 "Cancel" 로 보인다.
	place(E_SETTINGS_CONTROL::Cancel, L"BUTTON", L"Cancel", BS_PUSHBUTTON, 0, BUTTON_HEIGHT, IDCANCEL);
	for (const HWND hControl : m_Controls) { if (!hControl) { return(false); } }

	LOGFONTW Font{};
	if (message_font(m_nDpi, &Font)) { m_hFont = ::CreateFontIndirectW(&Font); }
	for (HWND hChild = ::GetWindow(m_hWnd, GW_CHILD); hChild; hChild = ::GetWindow(hChild, GW_HWNDNEXT))
	{
		::SendMessageW(hChild, WM_SETFONT, reinterpret_cast<WPARAM>(m_hFont), FALSE);
	}

	m_hTooltip = ::CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP,
		0, 0, 0, 0, m_hWnd, nullptr, _hInstance, nullptr);
	if (m_hTooltip)
	{
		// 이 앱은 comctl v6 매니페스트가 없어 V1 크기가 아니면 등록이 거절된다.
		TOOLINFOW Tool{};
		Tool.cbSize = TTTOOLINFOW_V1_SIZE;
		Tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
		Tool.hwnd = m_hWnd;
		Tool.uId = reinterpret_cast<UINT_PTR>(this->Control(E_SETTINGS_CONTROL::MultiSelection));
		Tool.lpszText = const_cast<LPWSTR>(L"끄면 카드 목록에서 한 번에 한 장만 선택합니다.");
		::SendMessageW(m_hTooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&Tool));
	}
	return(true);
}

bool C_SETTINGS_DIALOG::load_()
{
	const auto Policy = m_Ports.LoadPolicy ? m_Ports.LoadPolicy() : std::nullopt;
	if (!Policy)
	{
		if (m_Ports.ReportError) { m_Ports.ReportError(L"data_policy_settings 를 읽지 못했습니다."); }
		return(false);
	}
	m_sSplitPolicy = Policy->sSplitPolicy;

	const auto text_setting = [this](const char* _pszKey, const wchar_t* _pszDefault) {
		std::wstring sValue;
		return(m_Settings.GetString(_pszKey, &sValue) ? sValue : std::wstring(_pszDefault));
	};
	const auto fill_combo = [this](E_SETTINGS_CONTROL _eControl,
		std::initializer_list<const wchar_t*> _Items, const std::wstring& _sCurrent) {
		const HWND hCombo = this->Control(_eControl);
		int nSelected = -1;
		for (const wchar_t* pszItem : _Items)
		{
			const auto nIndex = ::SendMessageW(hCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(pszItem));
			if (_sCurrent == pszItem) { nSelected = static_cast<int>(nIndex); }
		}
		if (nSelected >= 0) { ::SendMessageW(hCombo, CB_SETCURSEL, static_cast<WPARAM>(nSelected), 0); }
		else { ::SetWindowTextW(hCombo, _sCurrent.c_str()); }
	};
	fill_combo(E_SETTINGS_CONTROL::TimeFormat,
		{ L"yyyy-MM-dd HH:mm", L"yyyy-MM-dd HH:mm:ss", L"yyyy년 M월 d일 AP h:mm" },
		text_setting("display/time_format", L"yyyy-MM-dd HH:mm"));
	fill_combo(E_SETTINGS_CONTROL::TimeZone, { L"system", L"UTC", L"Asia/Seoul" },
		text_setting("display/timezone", L"system"));

	// 글꼴. 저장값이 비면 원본 QFontComboBox 처럼 응용 기본 글꼴이 현재 값이 되고, 설치되지 않은
	// 이름은 목록 첫 항목을 보여 주되 값은 그대로 지닌다(실측).
	const HWND hFamily = this->Control(E_SETTINGS_CONTROL::FontFamily);
	m_FontFamilies = m_Ports.ListFontFamilies ? m_Ports.ListFontFamilies() : installed_families();
	for (const auto& sFamily : m_FontFamilies)
	{
		::SendMessageW(hFamily, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(sFamily.c_str()));
	}
	std::wstring sFamily = text_setting("editor/font_family", L"");
	if (sFamily.empty())
	{
		if (m_Ports.DefaultFontFamily) { sFamily = m_Ports.DefaultFontFamily(); }
		else
		{
			LOGFONTW Font{};
			if (message_font(m_nDpi, &Font)) { sFamily = Font.lfFaceName; }
		}
	}
	const auto itFamily = std::find_if(m_FontFamilies.begin(), m_FontFamilies.end(),
		[&sFamily](const std::wstring& _sItem) { return(same_text(_sItem, sFamily)); });
	const bool bInstalled = itFamily != m_FontFamilies.end();
	m_sLoadedFamily = bInstalled ? *itFamily : sFamily;
	if (!m_FontFamilies.empty())
	{
		::SendMessageW(hFamily, CB_SETCURSEL,
			bInstalled ? static_cast<WPARAM>(itFamily - m_FontFamilies.begin()) : 0, 0);
	}
	else { ::SetWindowTextW(hFamily, sFamily.c_str()); }
	m_sInitialFamilyText = window_text(hFamily);

	std::int64_t nFontSize = 11;
	if (!m_Settings.GetInteger("editor/font_size", &nFontSize)) { nFontSize = 11; }
	double dLineSpacing = 1.0;
	if (!m_Settings.GetDouble("editor/line_spacing", &dLineSpacing)) { dLineSpacing = 1.0; }
	const auto set_number = [this](E_SETTINGS_CONTROL _eControl, double _dValue) {
		S_NUMERIC_FIELD& Field = this->field_of_(_eControl);
		Field.dValue = pynote::shell::BoundNumericValue(_dValue, Field.Spec);
		this->commit_(Field);
	};
	set_number(E_SETTINGS_CONTROL::FontSize, static_cast<double>(nFontSize));
	set_number(E_SETTINGS_CONTROL::LineSpacing, dLineSpacing);
	set_number(E_SETTINGS_CONTROL::DraftIdleSeconds, static_cast<double>(Policy->nDraftIdleMs) / 1000.0);
	set_number(E_SETTINGS_CONTROL::PreviewLines, static_cast<double>(Policy->nPreviewLines));
	set_number(E_SETTINGS_CONTROL::BackupInterval, Policy->dBackupIntervalHours);
	set_number(E_SETTINGS_CONTROL::TrashRetentionDays, static_cast<double>(Policy->nTrashRetentionDays));

	bool bMultiSelection = false;
	const bool bHasMultiSelection = m_Settings.GetBool("cards/multi_selection_enabled", &bMultiSelection);
	::SendMessageW(this->Control(E_SETTINGS_CONTROL::MultiSelection), BM_SETCHECK,
		bHasMultiSelection && bMultiSelection ? BST_CHECKED : BST_UNCHECKED, 0);
	::SetWindowTextW(this->Control(E_SETTINGS_CONTROL::BackupLocation),
		text_setting("backup/location", L"").c_str());
	return(true);
}

void C_SETTINGS_DIALOG::layout_()
{
	if (!m_hWnd || m_Labels.size() != ROW_COUNT || !m_hFont) { return; }
	RECT Client{};
	::GetClientRect(m_hWnd, &Client);

	int nLabelWidth = 0;
	const HDC hDc = ::GetDC(m_hWnd);
	if (hDc)
	{
		const HGDIOBJ hPrevious = ::SelectObject(hDc, m_hFont);
		for (const wchar_t* pszLabel : ROW_LABELS)
		{
			SIZE Extent{};
			::GetTextExtentPoint32W(hDc, pszLabel, static_cast<int>(::wcslen(pszLabel)), &Extent);
			nLabelWidth = (std::max)(nLabelWidth, static_cast<int>(Extent.cx));
		}
		::SelectObject(hDc, hPrevious);
		::ReleaseDC(m_hWnd, hDc);
	}

	const int nMargin = this->scale_(MARGIN);
	const int nRow = this->scale_(ROW_HEIGHT);
	const int nStep = nRow + this->scale_(ROW_SPACING);
	const int nFieldLeft = nMargin + nLabelWidth + this->scale_(COLUMN_GAP);
	const int nFieldWidth = (std::max)(this->scale_(100), static_cast<int>(Client.right) - nMargin - nFieldLeft);
	const auto move = [](HWND _hWnd, int _nX, int _nY, int _nWidth, int _nHeight) {
		::MoveWindow(_hWnd, _nX, _nY, _nWidth, _nHeight, TRUE);
	};
	const auto row_top = [nMargin, nStep](int _nRow) { return(nMargin + _nRow * nStep); };
	for (int i = 0; i < ROW_COUNT; ++i) { move(m_Labels[i], nMargin, row_top(i), nLabelWidth, nRow); }

	// 콤보의 창 높이는 펼친 목록의 높이라 줄이지 않는다.
	move(this->Control(E_SETTINGS_CONTROL::TimeFormat), nFieldLeft, row_top(0), nFieldWidth, 8 * nRow);
	move(this->Control(E_SETTINGS_CONTROL::TimeZone), nFieldLeft, row_top(1), nFieldWidth, 8 * nRow);
	move(this->Control(E_SETTINGS_CONTROL::FontFamily), nFieldLeft, row_top(2), nFieldWidth, 14 * nRow);
	const int nSpin = this->scale_(SPIN_WIDTH);
	const int nSuffix = this->scale_(SUFFIX_WIDTH);
	const int numericRows[] = { 3, 4, 5, 6, 9, 10 };
	for (std::size_t i = 0; i < m_Fields.size(); ++i)
	{
		const int nEdit = nFieldWidth - nSpin - (i >= 4 ? nSuffix : 0);
		const int nTop = row_top(numericRows[i]);
		move(m_Fields[i].hEdit, nFieldLeft, nTop, nEdit, nRow);
		move(m_Fields[i].hSpin, nFieldLeft + nEdit, nTop, nSpin, nRow);
		if (i >= 4)
		{
			move(m_Suffixes[i - 4], nFieldLeft + nEdit + nSpin + this->scale_(4), nTop,
				nSuffix - this->scale_(4), nRow);
		}
	}
	move(this->Control(E_SETTINGS_CONTROL::MultiSelection), nFieldLeft, row_top(7), nFieldWidth, nRow);
	const int nBrowse = this->scale_(BROWSE_WIDTH);
	move(this->Control(E_SETTINGS_CONTROL::BackupLocation), nFieldLeft, row_top(8),
		nFieldWidth - nBrowse - this->scale_(ROW_SPACING), nRow);
	move(this->Control(E_SETTINGS_CONTROL::BackupBrowse), nFieldLeft + nFieldWidth - nBrowse,
		row_top(8), nBrowse, nRow);

	const int nButtonWidth = this->scale_(BUTTON_WIDTH);
	const int nButtonHeight = this->scale_(BUTTON_HEIGHT);
	const int nButtonTop = static_cast<int>(Client.bottom) - nMargin - nButtonHeight;
	const int nCancelLeft = static_cast<int>(Client.right) - nMargin - nButtonWidth;
	move(this->Control(E_SETTINGS_CONTROL::Cancel), nCancelLeft, nButtonTop, nButtonWidth, nButtonHeight);
	move(this->Control(E_SETTINGS_CONTROL::Save), nCancelLeft - this->scale_(ROW_SPACING) - nButtonWidth,
		nButtonTop, nButtonWidth, nButtonHeight);
}

void C_SETTINGS_DIALOG::browse_()
{
	if (!m_Ports.PickFolder) { return; }
	const HWND hEdit = this->Control(E_SETTINGS_CONTROL::BackupLocation);
	std::wstring sStart = window_text(hEdit);
	if (sStart.empty())
	{
		wchar_t Home[32768]{};
		if (::GetEnvironmentVariableW(L"USERPROFILE", Home, static_cast<DWORD>(std::size(Home))) > 0)
		{
			sStart = Home;
		}
	}
	const auto Picked = m_Ports.PickFolder(m_hWnd, sStart);
	if (!Picked || Picked->empty() || !m_hWnd) { return; }
	// 원본 QFileDialog 는 '/' 구분자로 돌려주고 그 문자열이 그대로 저장된다.
	std::wstring sPath = *Picked;
	std::replace(sPath.begin(), sPath.end(), L'\\', L'/');
	::SetWindowTextW(hEdit, sPath.c_str());
}

C_SETTINGS_DIALOG::S_NUMERIC_FIELD* C_SETTINGS_DIALOG::field_(HWND _hEdit)
{
	for (auto& Field : m_Fields) { if (Field.hEdit == _hEdit) { return(&Field); } }
	return(nullptr);
}

C_SETTINGS_DIALOG::S_NUMERIC_FIELD& C_SETTINGS_DIALOG::field_of_(E_SETTINGS_CONTROL _eControl)
{
	// 호출부는 create_controls_ 가 만든 숫자 칸만 넘긴다.
	return(*this->field_(this->Control(_eControl)));
}

void C_SETTINGS_DIALOG::set_text_(S_NUMERIC_FIELD& _Field, const std::wstring& _sText)
{
	m_bSettingText = true;
	::SetWindowTextW(_Field.hEdit, _sText.c_str());
	_Field.sText = _sText;
	m_bSettingText = false;
}

void C_SETTINGS_DIALOG::on_numeric_update_(S_NUMERIC_FIELD& _Field)
{
	if (m_bSettingText) { return; }
	const std::wstring sText = window_text(_Field.hEdit);
	double dValue = 0.0;
	const auto eState = pynote::shell::ValidateNumericText(sText, _Field.Spec, &dValue);
	if (eState == pynote::shell::E_NUMERIC_INPUT::Invalid)
	{
		// 원본 스핀 상자는 범위·형식을 깨는 입력 자체를 받지 않는다.
		this->set_text_(_Field, std::wstring(_Field.sText));
		::SendMessageW(_Field.hEdit, EM_SETSEL, _Field.nSelectionStart, _Field.nSelectionEnd);
		return;
	}
	_Field.sText = sText;
	if (eState == pynote::shell::E_NUMERIC_INPUT::Acceptable)
	{
		_Field.dValue = pynote::shell::BoundNumericValue(dValue, _Field.Spec);
	}
}

void C_SETTINGS_DIALOG::commit_(S_NUMERIC_FIELD& _Field)
{
	// 덜 친 값(범위 미달·빈 칸)은 마지막으로 받아들인 값으로 돌아간다.
	this->set_text_(_Field, pynote::shell::FormatNumericValue(_Field.dValue, _Field.Spec));
}

void C_SETTINGS_DIALOG::step_(S_NUMERIC_FIELD& _Field, int _nSteps)
{
	_Field.dValue = pynote::shell::BoundNumericValue(
		_Field.dValue + _nSteps * _Field.Spec.dStep, _Field.Spec);
	this->commit_(_Field);
	::SendMessageW(_Field.hEdit, EM_SETSEL, 0, -1);
}

std::wstring C_SETTINGS_DIALOG::combo_text_(E_SETTINGS_CONTROL _eControl) const
{
	const HWND hCombo = this->Control(_eControl);
	const std::wstring sText = window_text(hCombo);
	// 원본 편집형 콤보는 확정할 때 대소문자만 다른 항목을 항목 표기로 바꾼다.
	const auto nIndex = ::SendMessageW(hCombo, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1),
		reinterpret_cast<LPARAM>(sText.c_str()));
	if (nIndex == CB_ERR) { return(sText); }
	const auto nLength = ::SendMessageW(hCombo, CB_GETLBTEXTLEN, static_cast<WPARAM>(nIndex), 0);
	if (nLength <= 0) { return(sText); }
	std::wstring sItem(static_cast<std::size_t>(nLength) + 1, L'\0');
	::SendMessageW(hCombo, CB_GETLBTEXT, static_cast<WPARAM>(nIndex), reinterpret_cast<LPARAM>(sItem.data()));
	sItem.resize(static_cast<std::size_t>(nLength));
	return(sItem);
}

std::wstring C_SETTINGS_DIALOG::font_family_() const
{
	const std::wstring sText = window_text(this->Control(E_SETTINGS_CONTROL::FontFamily));
	if (!m_bFamilyTouched && sText == m_sInitialFamilyText) { return(m_sLoadedFamily); }
	return(this->combo_text_(E_SETTINGS_CONTROL::FontFamily));
}

LRESULT CALLBACK C_SETTINGS_DIALOG::WindowProcedure(
	HWND _hWnd, UINT _uMessage, WPARAM _wParam, LPARAM _lParam)
{
	auto* pDialog = reinterpret_cast<C_SETTINGS_DIALOG*>(::GetWindowLongPtrW(_hWnd, GWLP_USERDATA));
	if (_uMessage == WM_NCCREATE)
	{
		const auto* pCreate = reinterpret_cast<const CREATESTRUCTW*>(_lParam);
		pDialog = static_cast<C_SETTINGS_DIALOG*>(pCreate->lpCreateParams);
		pDialog->m_hWnd = _hWnd;
		::SetWindowLongPtrW(_hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pDialog));
	}
	return(pDialog ? pDialog->handle_message_(_uMessage, _wParam, _lParam) :
		::DefWindowProcW(_hWnd, _uMessage, _wParam, _lParam));
}

LRESULT CALLBACK C_SETTINGS_DIALOG::NumericSubclass(HWND _hWnd, UINT _uMessage, WPARAM _wParam,
	LPARAM _lParam, UINT_PTR _nSubclassId, DWORD_PTR _nReference)
{
	auto* pDialog = reinterpret_cast<C_SETTINGS_DIALOG*>(_nReference);
	S_NUMERIC_FIELD* pField = pDialog->field_(_hWnd);
	if (_uMessage == WM_NCDESTROY)
	{
		::RemoveWindowSubclass(_hWnd, &C_SETTINGS_DIALOG::NumericSubclass, _nSubclassId);
	}
	else if (pField)
	{
		if (_uMessage == WM_KEYDOWN)
		{
			const int nSteps = _wParam == VK_UP ? 1 : _wParam == VK_DOWN ? -1 :
				_wParam == VK_PRIOR ? 10 : _wParam == VK_NEXT ? -10 : 0;
			if (nSteps != 0) { pDialog->step_(*pField, nSteps); return(0); }
		}
		if (_uMessage == WM_MOUSEWHEEL)
		{
			pField->nWheelRemainder += GET_WHEEL_DELTA_WPARAM(_wParam);
			const int nNotches = pField->nWheelRemainder / WHEEL_DELTA;
			pField->nWheelRemainder -= nNotches * WHEEL_DELTA;
			if (nNotches != 0)
			{
				pDialog->step_(*pField, (GET_KEYSTATE_WPARAM(_wParam) & MK_CONTROL) ? nNotches * 10 : nNotches);
			}
			return(0);
		}
		// 거절할 때 되돌릴 선택 위치를 입력 직전에 기억한다.
		if (_uMessage == WM_CHAR || _uMessage == WM_KEYDOWN || _uMessage == WM_PASTE ||
			_uMessage == WM_CUT || _uMessage == WM_CLEAR || _uMessage == WM_UNDO ||
			_uMessage == EM_REPLACESEL)
		{
			::SendMessageW(_hWnd, EM_GETSEL, reinterpret_cast<WPARAM>(&pField->nSelectionStart),
				reinterpret_cast<LPARAM>(&pField->nSelectionEnd));
		}
	}
	return(::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam));
}

LRESULT C_SETTINGS_DIALOG::handle_message_(UINT _uMessage, WPARAM _wParam, LPARAM _lParam)
{
	const HWND hWindow = m_hWnd;
	switch (_uMessage)
	{
	case WM_CLOSE:
		this->Cancel();
		return(0);
	case DM_GETDEFID:
	{
		// 원본 autoDefault: 단추에 초점이 있으면 Enter 는 그 단추를 누른다.
		const HWND hFocus = ::GetFocus();
		int nId = IDOK;
		if (hFocus && (hFocus == this->Control(E_SETTINGS_CONTROL::BackupBrowse) ||
			hFocus == this->Control(E_SETTINGS_CONTROL::Cancel)))
		{
			nId = ::GetDlgCtrlID(hFocus);
		}
		return(MAKELRESULT(nId, DC_HASDEFID));
	}
	case WM_COMMAND:
	{
		const HWND hControl = reinterpret_cast<HWND>(_lParam);
		const WORD nCode = HIWORD(_wParam);
		if (LOWORD(_wParam) == IDOK && nCode == BN_CLICKED) { this->Apply(); return(0); }
		if (LOWORD(_wParam) == IDCANCEL && nCode == BN_CLICKED) { this->Cancel(); return(0); }
		if (!hControl) { break; }
		if (hControl == this->Control(E_SETTINGS_CONTROL::BackupBrowse))
		{
			if (nCode == BN_CLICKED) { this->browse_(); }
			return(0);
		}
		if (hControl == this->Control(E_SETTINGS_CONTROL::FontFamily))
		{
			if (nCode == CBN_EDITCHANGE || nCode == CBN_SELCHANGE) { m_bFamilyTouched = true; }
			return(0);
		}
		if (S_NUMERIC_FIELD* pField = this->field_(hControl))
		{
			if (nCode == EN_UPDATE) { this->on_numeric_update_(*pField); }
			else if (nCode == EN_KILLFOCUS) { this->commit_(*pField); }
		}
		return(0);
	}
	case WM_NOTIFY:
	{
		const auto* pHeader = reinterpret_cast<const NMHDR*>(_lParam);
		if (pHeader->code != UDN_DELTAPOS) { break; }
		for (auto& Field : m_Fields)
		{
			if (Field.hSpin == pHeader->hwndFrom)
			{
				this->step_(Field, reinterpret_cast<const NMUPDOWN*>(_lParam)->iDelta);
				return(TRUE);
			}
		}
		break;
	}
	case WM_SIZE:
		this->layout_();
		return(0);
	case WM_GETMINMAXINFO:
	{
		RECT Frame{ 0, 0, this->scale_(DIALOG_WIDTH), this->scale_(DIALOG_HEIGHT) };
		::AdjustWindowRectExForDpi(&Frame, static_cast<DWORD>(::GetWindowLongW(m_hWnd, GWL_STYLE)), FALSE,
			static_cast<DWORD>(::GetWindowLongW(m_hWnd, GWL_EXSTYLE)), m_nDpi);
		reinterpret_cast<MINMAXINFO*>(_lParam)->ptMinTrackSize =
			POINT{ Frame.right - Frame.left, Frame.bottom - Frame.top };
		return(0);
	}
	case WM_DPICHANGED:
	{
		m_nDpi = HIWORD(_wParam);
		LOGFONTW Font{};
		if (message_font(m_nDpi, &Font))
		{
			const HFONT hFont = ::CreateFontIndirectW(&Font);
			if (hFont)
			{
				for (HWND hChild = ::GetWindow(m_hWnd, GW_CHILD); hChild; hChild = ::GetWindow(hChild, GW_HWNDNEXT))
				{
					::SendMessageW(hChild, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
				}
				if (m_hFont) { ::DeleteObject(m_hFont); }
				m_hFont = hFont;
			}
		}
		const RECT* pSuggested = reinterpret_cast<const RECT*>(_lParam);
		::SetWindowPos(m_hWnd, nullptr, pSuggested->left, pSuggested->top,
			pSuggested->right - pSuggested->left, pSuggested->bottom - pSuggested->top,
			SWP_NOZORDER | SWP_NOACTIVATE);
		this->layout_();
		return(0);
	}
	case WM_NCDESTROY:
		::SetWindowLongPtrW(m_hWnd, GWLP_USERDATA, 0);
		m_hWnd = nullptr;
		m_hTooltip = nullptr;
		std::fill(std::begin(m_Controls), std::end(m_Controls), nullptr);
		m_Labels.clear();
		m_Suffixes.clear();
		m_Fields.clear();
		if (m_hFont) { ::DeleteObject(m_hFont); m_hFont = nullptr; }
		break;
	default:
		break;
	}
	return(::DefWindowProcW(hWindow, _uMessage, _wParam, _lParam));
}
