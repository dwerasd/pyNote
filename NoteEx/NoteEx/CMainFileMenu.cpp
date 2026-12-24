#include "framework.h"
#include "CMain.h"

// 파일 메뉴의 내보내기·DB 백업·복원과 도움말 메뉴(원본 main_window.py 의 _export_active_document ·
// _create_backup · _restore_backup_to_file · _show_first_run_notice · _show_data_location ·
// _show_licenses, document_page.py 의 _export_cards)와 그 시스템 대화상자다.

#include "CApplication.h"
#include "CWindowLayout.h"
#include "pynote/core/application/export.h"
#include "pynote/core/storage/backup.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/platform/win32_device_settings.h"
#include "pynote/platform/win32_file_system.h"

#include <algorithm>
#include <commdlg.h>
#include <ctime>
#include <cwchar>
#include <cwctype>
#include <filesystem>

#pragma comment(lib, "Comdlg32")

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;

	constexpr int NOTICE_PADDING_DIP = 8;
	constexpr wchar_t EXPORT_FILTER_TEXT[] = L"텍스트 파일 (*.txt)";
	constexpr WORD NEWLINE_LABEL_ID = 101;
	constexpr WORD NEWLINE_COMBO_ID = 102;

	std::string utf8_of(const std::wstring& _sText)
	{
		if (_sText.empty()) { return(std::string()); }
		const int nSize = ::WideCharToMultiByte(CP_UTF8, 0, _sText.data(),
			static_cast<int>(_sText.size()), nullptr, 0, nullptr, nullptr);
		std::string sResult(static_cast<std::size_t>(nSize), '\0');
		::WideCharToMultiByte(CP_UTF8, 0, _sText.data(), static_cast<int>(_sText.size()),
			sResult.data(), nSize, nullptr, nullptr);
		return(sResult);
	}

	// core 의 좁은 한글 문구는 CP949 이고 경로·sqlite 문구는 UTF-8 이다. 문구가 경로로 끝나면
	// 둘을 따로 풀어 한글 경로가 깨지지 않게 한다.
	std::wstring core_text(const std::string& _sMessage, const std::wstring& _sPath = std::wstring())
	{
		const auto decode = [](const std::string& _sValue)
		{
			UINT nCodePage = CP_UTF8;
			int nSize = ::MultiByteToWideChar(nCodePage, MB_ERR_INVALID_CHARS,
				_sValue.data(), static_cast<int>(_sValue.size()), nullptr, 0);
			if (nSize <= 0)
			{
				nCodePage = 949;
				nSize = ::MultiByteToWideChar(nCodePage, 0,
					_sValue.data(), static_cast<int>(_sValue.size()), nullptr, 0);
			}
			std::wstring sResult(static_cast<std::size_t>((std::max)(nSize, 0)), L'\0');
			::MultiByteToWideChar(nCodePage, 0, _sValue.data(), static_cast<int>(_sValue.size()),
				sResult.data(), nSize);
			return(sResult);
		};
		const std::string sPath = utf8_of(_sPath);
		if (!sPath.empty() && _sMessage.ends_with(sPath))
		{
			return(decode(_sMessage.substr(0, _sMessage.size() - sPath.size())) + _sPath);
		}
		return(decode(_sMessage));
	}

	S_FILE_PICK make_pick(bool _bSave, const wchar_t* _pszTitle, std::wstring _sInitialPath)
	{
		S_FILE_PICK Request;
		Request.bSave = _bSave;
		Request.sTitle = _pszTitle;
		Request.sInitialPath = std::move(_sInitialPath);
		return(Request);
	}

	S_FILE_PICK make_export_pick(const wchar_t* _pszTitle, std::wstring _sInitialPath)
	{
		S_FILE_PICK Request = make_pick(true, _pszTitle, std::move(_sInitialPath));
		Request.Filters = { { EXPORT_FILTER_TEXT, L"*.txt" }, { L"Markdown (*.md)", L"*.md" } };
		return(Request);
	}

	S_FILE_PICK make_database_pick(bool _bSave, const wchar_t* _pszTitle, std::wstring _sInitialPath)
	{
		S_FILE_PICK Request = make_pick(_bSave, _pszTitle, std::move(_sInitialPath));
		Request.Filters = { { L"SQLite DB (*.sqlite3)", L"*.sqlite3" } };
		return(Request);
	}

	// 확장자 없는 이름에는 고른 형식의 확장자를 붙인다(원본 path.with_suffix).
	std::wstring with_export_suffix(const S_PICKED_FILE& _Picked)
	{
		if (!std::filesystem::path(_Picked.sPath).extension().empty()) { return(_Picked.sPath); }
		return(_Picked.sPath + (_Picked.nFilter == 1 ? L".md" : L".txt"));
	}

	// 원본 export_cards 의 파일 쓰기 절반 - 부모 폴더를 만들고 그 자리에 바로 덮어쓴다.
	bool write_export_file(const std::string& _sPath, const std::string& _sContent, std::string* _psError)
	{
		const std::filesystem::path Path(core_text(_sPath));
		DWORD nError = ERROR_SUCCESS;
		std::error_code Error;
		std::filesystem::create_directories(Path.parent_path(), Error);
		if (Error) { nError = static_cast<DWORD>(Error.value()); }
		else
		{
			const HANDLE hFile = ::CreateFileW(Path.c_str(), GENERIC_WRITE,
				FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (hFile == INVALID_HANDLE_VALUE) { nError = ::GetLastError(); }
			else
			{
				std::size_t nDone = 0;
				while (nDone < _sContent.size() && nError == ERROR_SUCCESS)
				{
					DWORD nWritten = 0;
					const DWORD nChunk = static_cast<DWORD>(
						(std::min)(_sContent.size() - nDone, static_cast<std::size_t>(1U << 20)));
					if (!::WriteFile(hFile, _sContent.data() + nDone, nChunk, &nWritten, nullptr))
					{
						nError = ::GetLastError();
					}
					nDone += nWritten;
				}
				if (!::CloseHandle(hFile) && nError == ERROR_SUCCESS) { nError = ::GetLastError(); }
			}
		}
		if (nError == ERROR_SUCCESS) { return(true); }
		wchar_t szMessage[512] = {};
		::FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, nError, 0,
			szMessage, static_cast<DWORD>(std::size(szMessage)), nullptr);
		if (_psError) { *_psError = utf8_of(std::wstring(szMessage) + L"\n" + Path.native()); }
		return(false);
	}

	std::vector<WORD> newline_template()
	{
		std::vector<WORD> Words;
		const auto push_dword = [&Words](DWORD _dwValue)
		{
			Words.push_back(LOWORD(_dwValue));
			Words.push_back(HIWORD(_dwValue));
		};
		const auto push_text = [&Words](const wchar_t* _pszText)
		{
			for (const wchar_t* p = _pszText; *p; ++p) { Words.push_back(static_cast<WORD>(*p)); }
			Words.push_back(0);
		};
		push_dword(DS_SETFONT | DS_MODALFRAME | DS_CENTER | WS_POPUP | WS_CAPTION | WS_SYSMENU);
		push_dword(0);
		Words.push_back(0);		// 컨트롤 수
		Words.push_back(0);		// x
		Words.push_back(0);		// y
		Words.push_back(180);	// cx
		Words.push_back(62);	// cy
		Words.push_back(0);		// 메뉴
		Words.push_back(0);		// 클래스
		push_text(L"줄바꿈 형식");
		Words.push_back(9);
		push_text(L"MS Shell Dlg 2");
		return(Words);
	}

	// 결과: 0 취소, 1 LF, 2 CRLF.
	INT_PTR CALLBACK newline_procedure(HWND _hDialog, UINT _uMessage, WPARAM _wParam, LPARAM)
	{
		if (_uMessage == WM_INITDIALOG)
		{
			const auto create = [_hDialog](const wchar_t* _pszClass, const wchar_t* _pszText, DWORD _nStyle,
				int _nX, int _nY, int _nWidth, int _nHeight, WORD _nId)
			{
				RECT Frame{ _nX, _nY, _nX + _nWidth, _nY + _nHeight };
				::MapDialogRect(_hDialog, &Frame);
				const HWND hControl = ::CreateWindowExW(0, _pszClass, _pszText, WS_CHILD | WS_VISIBLE | _nStyle,
					Frame.left, Frame.top, Frame.right - Frame.left, Frame.bottom - Frame.top, _hDialog,
					reinterpret_cast<HMENU>(static_cast<UINT_PTR>(_nId)), nullptr, nullptr);
				::SendMessageW(hControl, WM_SETFONT,
					static_cast<WPARAM>(::SendMessageW(_hDialog, WM_GETFONT, 0, 0)), FALSE);
				return(hControl);
			};
			create(L"STATIC", L"내보내기 줄바꿈", 0, 7, 7, 166, 10, NEWLINE_LABEL_ID);
			const HWND hCombo = create(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST,
				7, 19, 166, 60, NEWLINE_COMBO_ID);
			::SendMessageW(hCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"LF"));
			::SendMessageW(hCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"CRLF"));
			::SendMessageW(hCombo, CB_SETCURSEL, 0, 0);
			create(L"BUTTON", L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON, 69, 41, 50, 14, IDOK);
			create(L"BUTTON", L"Cancel", WS_TABSTOP | BS_PUSHBUTTON, 123, 41, 50, 14, IDCANCEL);
			::SendMessageW(_hDialog, DM_SETDEFID, IDOK, 0);
			return(TRUE);
		}
		if (_uMessage == WM_COMMAND && LOWORD(_wParam) == IDOK)
		{
			const LRESULT nIndex = ::SendDlgItemMessageW(_hDialog, NEWLINE_COMBO_ID, CB_GETCURSEL, 0, 0);
			::EndDialog(_hDialog, nIndex == 1 ? 2 : 1);
			return(TRUE);
		}
		if (_uMessage == WM_COMMAND && LOWORD(_wParam) == IDCANCEL)
		{
			::EndDialog(_hDialog, 0);
			return(TRUE);
		}
		return(FALSE);
	}
}

std::optional<S_PICKED_FILE> PickFileWithSystemDialog(HWND _hOwner, const S_FILE_PICK& _Request)
{
	std::wstring sFilter;
	for (const auto& [sName, sPattern] : _Request.Filters)
	{
		sFilter += sName;
		sFilter.push_back(L'\0');
		sFilter += sPattern;
		sFilter.push_back(L'\0');
	}
	std::wstring sBuffer(32768, L'\0');
	_Request.sInitialPath.copy(sBuffer.data(), sBuffer.size() - 1);
	// 저장 대화상자는 고른 형식의 확장자를 붙여 덮어쓰기를 묻는다(Qt 의 Windows 대화상자와 같다).
	std::wstring sDefaultSuffix;
	if (!_Request.Filters.empty() && _Request.Filters.front().second.starts_with(L"*."))
	{
		sDefaultSuffix = _Request.Filters.front().second.substr(2);
	}
	OPENFILENAMEW Name{};
	Name.lStructSize = sizeof(Name);
	Name.hwndOwner = _hOwner;
	Name.lpstrFilter = sFilter.c_str();
	Name.nFilterIndex = 1;
	Name.lpstrFile = sBuffer.data();
	Name.nMaxFile = static_cast<DWORD>(sBuffer.size());
	Name.lpstrTitle = _Request.sTitle.c_str();
	Name.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_HIDEREADONLY | OFN_PATHMUSTEXIST |
		(_Request.bSave ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
	if (_Request.bSave && !sDefaultSuffix.empty()) { Name.lpstrDefExt = sDefaultSuffix.c_str(); }
	if (!(_Request.bSave ? ::GetSaveFileNameW(&Name) : ::GetOpenFileNameW(&Name))) { return(std::nullopt); }
	return(S_PICKED_FILE{ std::wstring(sBuffer.c_str()),
		Name.nFilterIndex > 0 ? static_cast<std::size_t>(Name.nFilterIndex - 1) : 0 });
}

std::optional<bool> PickNewlineWithDialog(HWND _hOwner)
{
	const std::vector<WORD> Template = newline_template();
	const INT_PTR nResult = ::DialogBoxIndirectParamW(::GetModuleHandleW(nullptr),
		reinterpret_cast<const DLGTEMPLATE*>(Template.data()), _hOwner, &newline_procedure, 0);
	if (nResult != 1 && nResult != 2) { return(std::nullopt); }
	return(nResult == 2);
}

LRESULT C_MAIN::OnExportText(WORD, WORD, HWND, BOOL&)
{
	if (!m_pApplication) { return(0); }
	const S_APPLICATION_SERVICES& Services = m_pApplication->Services();
	const auto report = [this, &Services](const wchar_t* _pszTitle, const std::wstring& _sText, UINT _nIcon)
	{
		if (Services.ShowMessage) { Services.ShowMessage(this->m_hWnd, _pszTitle, _sText, _nIcon); }
	};
	if (!m_sDocumentId) { report(L"내보내기", L"활성 문서가 없습니다.", MB_ICONWARNING); return(0); }
	const std::string sDocumentId = *m_sDocumentId;
	if (!Services.PickFile) { return(0); }
	const auto Picked = Services.PickFile(this->m_hWnd, make_export_pick(L"TXT/Markdown 내보내기", L""));
	if (!Picked || Picked->sPath.empty()) { return(0); }
	const std::wstring sPath = with_export_suffix(*Picked);
	if (!Services.PickExportNewline) { return(0); }
	const auto bCrlf = Services.PickExportNewline(this->m_hWnd);
	if (!bCrlf) { return(0); }

	storage::C_REPOSITORIES& Repositories = m_pApplication->Repositories();
	domain::S_DOCUMENT Document;
	std::vector<domain::S_CARD> Cards;
	if (Repositories.GetDocument(sDocumentId, &Document) != storage::E_REPO_RESULT::Ok ||
		Repositories.ListCards(sDocumentId, &Cards) != storage::E_REPO_RESULT::Ok)
	{
		report(L"내보내기 실패", L"문서를 읽지 못했습니다: " + core_text(sDocumentId), MB_ICONERROR);
		return(0);
	}
	std::string sError;
	const auto eResult = app::ExportCards(utf8_of(sPath), Cards,
		*bCrlf ? app::E_NEWLINE_FORMAT::Crlf : app::E_NEWLINE_FORMAT::Lf, &write_export_file, &sError);
	if (eResult != app::E_EXPORT_RESULT::Ok)
	{
		report(L"내보내기 실패", eResult == app::E_EXPORT_RESULT::InvalidSuffix
			? std::wstring(L"TXT 또는 Markdown(.txt, .md) 파일만 내보낼 수 있습니다.") : core_text(sError),
			MB_ICONERROR);
	}
	return(0);
}

void C_MAIN::export_cards_(const std::vector<std::string>& _CardIds)
{
	if (!m_pApplication || !m_sDocumentId) { return; }
	const S_APPLICATION_SERVICES& Services = m_pApplication->Services();
	std::vector<domain::S_CARD> Cards;
	for (const std::string& sCardId : _CardIds)
	{
		domain::S_CARD Card;
		if (m_pApplication->Repositories().GetCard(sCardId, &Card) == storage::E_REPO_RESULT::Ok &&
			Card.sDocumentId == *m_sDocumentId && !Card.nDeletedAtUs)
		{
			Cards.push_back(std::move(Card));
		}
	}
	if (Cards.empty() || !Services.PickFile) { return; }
	const auto First = std::min_element(Cards.begin(), Cards.end(),
		[](const domain::S_CARD& _Left, const domain::S_CARD& _Right)
		{
			return(_Left.nPositionKey != _Right.nPositionKey
				? _Left.nPositionKey < _Right.nPositionKey : _Left.sId < _Right.sId);
		});
	const std::time_t nSeconds = static_cast<std::time_t>(First->nCreatedAtUs / 1000000);
	std::tm Local{};
	if (::localtime_s(&Local, &nSeconds) != 0) { return; }
	wchar_t szName[64] = {};
	std::swprintf(szName, std::size(szName), L"pyNote_카드_%04d%02d%02d_%02d%02d%02d.txt",
		Local.tm_year + 1900, Local.tm_mon + 1, Local.tm_mday, Local.tm_hour, Local.tm_min, Local.tm_sec);
	const auto Picked = Services.PickFile(this->m_hWnd, make_export_pick(L"카드 파일로 내보내기", szName));
	if (!Picked || Picked->sPath.empty()) { return; }
	std::string sError;
	const auto eResult = app::ExportCards(utf8_of(with_export_suffix(*Picked)), Cards,
		app::E_NEWLINE_FORMAT::Lf, &write_export_file, &sError);
	if (eResult != app::E_EXPORT_RESULT::Ok && Services.ShowMessage)
	{
		Services.ShowMessage(this->m_hWnd, L"카드 내보내기 실패", eResult == app::E_EXPORT_RESULT::InvalidSuffix
			? std::wstring(L"TXT 또는 Markdown(.txt, .md) 파일만 내보낼 수 있습니다.") : core_text(sError),
			MB_ICONERROR);
	}
}

LRESULT C_MAIN::OnCreateBackup(WORD, WORD, HWND, BOOL&)
{
	if (!m_pApplication || !m_pApplication->Services().PickFile) { return(0); }
	const S_APPLICATION_SERVICES& Services = m_pApplication->Services();
	const std::wstring sSource = m_pApplication->DatabasePath();
	const auto Picked = Services.PickFile(this->m_hWnd, make_database_pick(true, L"DB 백업 만들기",
		std::filesystem::path(sSource).replace_extension(L".backup.sqlite3").native()));
	if (!Picked || Picked->sPath.empty()) { return(0); }
	pynote::platform::C_WIN32_FILE_SYSTEM FileSystem;
	storage::C_BACKUP_SERVICE Backup(FileSystem);
	storage::S_BACKUP_INSPECTION Inspection;
	if (Backup.Create(utf8_of(sSource), utf8_of(Picked->sPath), &Inspection) != storage::E_BACKUP_RESULT::Ok &&
		Services.ShowMessage)
	{
		Services.ShowMessage(this->m_hWnd, L"백업 실패",
			core_text(Backup.LastError(), Picked->sPath), MB_ICONERROR);
	}
	return(0);
}

LRESULT C_MAIN::OnRestoreBackup(WORD, WORD, HWND, BOOL&)
{
	if (!m_pApplication || !m_pApplication->Services().PickFile) { return(0); }
	const S_APPLICATION_SERVICES& Services = m_pApplication->Services();
	const auto Source = Services.PickFile(this->m_hWnd, make_database_pick(false, L"복원할 DB 백업", L""));
	if (!Source || Source->sPath.empty()) { return(0); }
	pynote::platform::C_WIN32_FILE_SYSTEM FileSystem;
	storage::C_BACKUP_SERVICE Backup(FileSystem);
	storage::S_BACKUP_INSPECTION Inspection;
	if (Backup.Inspect(utf8_of(Source->sPath), &Inspection) != storage::E_BACKUP_RESULT::Ok)
	{
		if (Services.ShowMessage)
		{
			Services.ShowMessage(this->m_hWnd, L"백업 검증 실패",
				core_text(Backup.LastError(), Source->sPath), MB_ICONERROR);
		}
		return(0);
	}
	const auto Destination = Services.PickFile(this->m_hWnd,
		make_database_pick(true, L"검증된 백업을 새 DB 파일로 복원", L""));
	if (!Destination || Destination->sPath.empty()) { return(0); }
	// 원본 restore_database 의 기본값 overwrite=False - 열려 있는 DB 를 포함해 기존 파일은 건드리지 않는다.
	if (Backup.Restore(utf8_of(Source->sPath), utf8_of(Destination->sPath), false, &Inspection) !=
		storage::E_BACKUP_RESULT::Ok && Services.ShowMessage)
	{
		Services.ShowMessage(this->m_hWnd, L"백업 복원 실패",
			core_text(Backup.LastError(), Destination->sPath), MB_ICONERROR);
	}
	return(0);
}

void C_MAIN::show_first_run_(bool _bForce)
{
	if (!m_pApplication) { return; }
	pynote::platform::C_WIN32_DEVICE_SETTINGS& Settings = m_pApplication->Settings();
	bool bShown = false;
	if (!_bForce && Settings.GetBool("first_run/guide_shown", &bShown) && bShown) { return; }
	const std::wstring sMessage =
		L"처음 사용 안내 \u2014 ‘위치’는 문서 안에서 이동 가능한 현재 순서이고, "
		L"‘기록 #’은 바뀌지 않는 최초 생성 순번입니다. 사용자 데이터: " + m_pApplication->DatabasePath();
	if (_bForce)
	{
		const auto& Show = m_pApplication->Services().ShowMessage;
		if (Show) { Show(this->m_hWnd, L"pyNote 처음 사용 안내", sMessage, MB_ICONINFORMATION); }
	}
	else
	{
		// SS_EDITCONTROL 은 공백 없는 긴 경로도 띠 안에서 꺾는다.
		m_hNotice = ::CreateWindowExW(0, L"STATIC", sMessage.c_str(),
			WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX | SS_EDITCONTROL, 0, 0, 0, 0,
			this->m_hWnd, nullptr, m_hInst, nullptr);
		if (!m_hNotice) { return; }
		this->layout_children();
		::InvalidateRect(this->m_hWnd, nullptr, FALSE);
	}
	Settings.SetBool("first_run/guide_shown", true);
	if (!Settings.Sync()) { DBGPRINT(L"처음 사용 안내 표시 기록을 저장하지 못했습니다"); }
}

int C_MAIN::layout_notice_(const RECT& _Client)
{
	if (!m_hNotice) { return(0); }
	const UINT nDpi = ::GetDpiForWindow(this->m_hWnd);
	if (!m_NoticeFont.IsNull()) { m_NoticeFont.DeleteObject(); }
	NONCLIENTMETRICSW Metrics{};
	Metrics.cbSize = sizeof(Metrics);
	if (::SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(Metrics), &Metrics, 0, nDpi))
	{
		m_NoticeFont.CreateFontIndirect(&Metrics.lfMessageFont);
	}
	const int nPadding = pynote::shell::DipsToPixels(NOTICE_PADDING_DIP, nDpi);
	const int nWidth = (std::max)(1, static_cast<int>(_Client.right - _Client.left) - 2 * nPadding);
	std::wstring sText(static_cast<std::size_t>(::GetWindowTextLengthW(m_hNotice)) + 1, L'\0');
	::GetWindowTextW(m_hNotice, sText.data(), static_cast<int>(sText.size()));
	RECT Measure{ 0, 0, nWidth, 0 };
	{
		CClientDC Dc(m_hNotice);
		const HFONT hOld = Dc.SelectFont(m_NoticeFont);
		::DrawTextW(Dc, sText.c_str(), -1, &Measure,
			DT_CALCRECT | DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX);
		Dc.SelectFont(hOld);
	}
	::SendMessageW(m_hNotice, WM_SETFONT, reinterpret_cast<WPARAM>(static_cast<HFONT>(m_NoticeFont)), TRUE);
	::MoveWindow(m_hNotice, _Client.left + nPadding, _Client.top + nPadding,
		nWidth, Measure.bottom, TRUE);
	const int nHeight = Measure.bottom + 2 * nPadding;
	const RECT Band{ _Client.left, _Client.top, _Client.right, _Client.top + nHeight };
	::InvalidateRect(this->m_hWnd, &Band, FALSE);
	return(nHeight);
}

LRESULT C_MAIN::OnNoticeColor(UINT, WPARAM _wParam, LPARAM _lParam, BOOL& _bHandled)
{
	if (!m_hNotice || reinterpret_cast<HWND>(_lParam) != m_hNotice)
	{
		_bHandled = FALSE;
		return(0);
	}
	::SetBkColor(reinterpret_cast<HDC>(_wParam), ::GetSysColor(COLOR_BTNFACE));
	return(reinterpret_cast<LRESULT>(::GetSysColorBrush(COLOR_BTNFACE)));
}

LRESULT C_MAIN::OnFirstRunGuide(WORD, WORD, HWND, BOOL&)
{
	this->show_first_run_(true);
	return(0);
}

LRESULT C_MAIN::OnDataLocation(WORD, WORD, HWND, BOOL&)
{
	if (m_pApplication && m_pApplication->Services().ShowMessage)
	{
		m_pApplication->Services().ShowMessage(this->m_hWnd, L"사용자 데이터 위치",
			m_pApplication->DatabasePath(), MB_ICONINFORMATION);
	}
	return(0);
}

LRESULT C_MAIN::OnLicenses(WORD, WORD, HWND, BOOL&)
{
	// 원본 문구는 PySide6 고지다. 네이티브판은 THIRD_PARTY_NOTICES.md 의 NoteEx 구성요소를 적는다.
	if (m_pApplication && m_pApplication->Services().ShowMessage)
	{
		m_pApplication->Services().ShowMessage(this->m_hWnd, L"오픈소스 라이선스",
			L"NoteEx는 SQLite(public domain), WTL(MS-PL), Google CCTZ(Apache-2.0), "
			L"IANA Time Zone Database, Unicode Character Database 를 사용합니다.\n"
			L"라이선스 고지는 THIRD_PARTY_NOTICES.md를 확인하세요.", MB_ICONINFORMATION);
	}
	return(0);
}
