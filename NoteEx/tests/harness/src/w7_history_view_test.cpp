#include <catch_amalgamated.hpp>

#include "CDocumentPage.h"
#include "CHistoryView.h"
#include "CThreadModalGuard.h"
#include "pynote/harness/win32_harness.h"

#include <commctrl.h>
#include <richedit.h>
#include <sqlite3/sqlite3.h>

// windows.h 의 CreateEvent 매크로가 repositories.h 의 멤버 이름을 바꾸기 전에 걷는다.
#ifdef CreateEvent
#undef CreateEvent
#endif

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/draft_coordinator.h"
#include "pynote/core/application/history_service.h"
#include "pynote/core/application/save_coordinator.h"
#include "pynote/core/application/workspace_state.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/storage/migration_runner.h"
#include "pynote/core/storage/repositories.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "NoteExCore")

// 원본 tests/ui/test_history_view.py 의 이식과 history_view.py 의 경계 동작 시험이다.

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::TestWindow;
	using pynote::harness::drain_messages;
	using pynote::harness::wait_until;
	using std::chrono_literals::operator""ms;

	std::string u8s(const char8_t* _psz) { return(std::string(reinterpret_cast<const char*>(_psz))); }

	const std::string DOCUMENT_ID = "document-ui-history";
	const std::string CARD_ID = "card-ui-history";
	const std::string WORKSPACE_ID = "window-history";
	const std::wstring TIME_TEXT = L"1970-01-01 09:00:00";
	const std::wstring PICK_TWO = L"리비전 두 개를 선택하면 줄·글자 단위 차이를 표시합니다.";

	domain::S_TIME_ZONE_RESOLUTION fixed_zone(std::int64_t)
	{
		domain::S_TIME_ZONE_RESOLUTION Result;
		Result.sRequestedId = "system";
		Result.sCanonicalId = "system";
		Result.nYear = 1970;
		Result.nMonth = 1;
		Result.nDay = 1;
		Result.nHour = 9;
		Result.eSource = domain::E_TIME_ZONE_RESOLUTION_SOURCE::System;
		Result.eError = domain::E_TIME_ZONE_RESOLUTION_ERROR::None;
		Result.bValid = true;
		return(Result);
	}

	std::wstring window_text(HWND _hWnd)
	{
		std::wstring sText(4096, L'\0');
		sText.resize(static_cast<std::size_t>(::GetWindowTextW(_hWnd, sText.data(),
			static_cast<int>(sText.size()))));
		return(sText);
	}

	// RichEdit 의 줄바꿈은 '\r' 하나로 읽힌다.
	std::wstring rich_text(HWND _hRich)
	{
		std::wstring sText(65536, L'\0');
		GETTEXTEX Get{};
		Get.cb = static_cast<DWORD>(sText.size() * sizeof(wchar_t));
		Get.flags = GT_DEFAULT;
		Get.codepage = 1200;
		sText.resize(static_cast<std::size_t>(::SendMessageW(_hRich, EM_GETTEXTEX,
			reinterpret_cast<WPARAM>(&Get), reinterpret_cast<LPARAM>(sText.data()))));
		return(sText);
	}

	bool contains(const std::wstring& _sText, const std::wstring& _sPart)
	{
		return(_sText.find(_sPart) != std::wstring::npos);
	}

	CHARFORMAT2W format_at(HWND _hRich, const std::wstring& _sFind, std::size_t _nOffset = 0)
	{
		const std::size_t nFound = rich_text(_hRich).find(_sFind);
		REQUIRE(nFound != std::wstring::npos);
		const LONG nStart = static_cast<LONG>(nFound + _nOffset);
		CHARRANGE Range{ nStart, nStart + 1 };
		::SendMessageW(_hRich, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&Range));
		CHARFORMAT2W Format{};
		Format.cbSize = sizeof(Format);
		::SendMessageW(_hRich, EM_GETCHARFORMAT, SCF_SELECTION, reinterpret_cast<LPARAM>(&Format));
		return(Format);
	}

	std::wstring row_text(HWND _hList, int _nItem)
	{
		std::wstring sText(1024, L'\0');
		LVITEMW Item{};
		Item.cchTextMax = static_cast<int>(sText.size());
		Item.pszText = sText.data();
		sText.resize(static_cast<std::size_t>(::SendMessageW(_hList, LVM_GETITEMTEXTW,
			static_cast<WPARAM>(_nItem), reinterpret_cast<LPARAM>(&Item))));
		return(sText);
	}

	std::wstring tab_text(HWND _hTab, int _nItem)
	{
		wchar_t szText[64]{};
		TCITEMW Item{};
		Item.mask = TCIF_TEXT;
		Item.pszText = szText;
		Item.cchTextMax = 64;
		::SendMessageW(_hTab, TCM_GETITEMW, static_cast<WPARAM>(_nItem), reinterpret_cast<LPARAM>(&Item));
		return(szText);
	}

	// 원본 clearSelection + setSelected + setCurrentItem.
	void select_rows(HWND _hList, std::initializer_list<int> _Rows, int _nCurrent)
	{
		ListView_SetItemState(_hList, -1, 0, LVIS_SELECTED);
		for (const int nRow : _Rows) { ListView_SetItemState(_hList, nRow, LVIS_SELECTED, LVIS_SELECTED); }
		if (_nCurrent >= 0) { ListView_SetItemState(_hList, _nCurrent, LVIS_FOCUSED, LVIS_FOCUSED); }
		drain_messages();
	}

	bool enabled(HWND _hWnd) { return(::IsWindowEnabled(_hWnd) != FALSE); }
	bool shown(HWND _hWnd) { return((::GetWindowLongPtrW(_hWnd, GWL_STYLE) & WS_VISIBLE) != 0); }

	class C_FIXTURE
	{
	public:
		C_FIXTURE()
			: m_Path(std::filesystem::temp_directory_path() /
				("NoteEx-history-" + std::to_string(::GetCurrentProcessId()) + "-" +
				std::to_string(++s_nSequence) + ".db")),
			  m_Repositories(m_Database), m_DraftStore(m_Database, m_Repositories),
			  m_Parent(pynote::harness::TestWindowOptions{ L"history view", 900, 800, true })
		{
			this->remove_();
			REQUIRE(m_Database.Open(m_Path.string()));
			storage::C_MIGRATION_RUNNER Runner;
			Runner.SetExistingDatabase(false, m_Path.string());
			REQUIRE(Runner.Run(m_Database) == storage::E_MIGRATE_RESULT::Ok);
			this->create_card_();
			domain::S_WORKSPACE_WINDOW Workspace;
			REQUIRE(m_Repositories.SaveWorkspaceWindow(
				WORKSPACE_ID, { DOCUMENT_ID }, DOCUMENT_ID, &Workspace) == storage::E_REPO_RESULT::Ok);
			m_History = std::make_unique<app::C_HISTORY_SERVICE>(m_Database, m_Repositories,
				[]() { return(std::int64_t{ 4000 }); }, [this]() { return(this->next_id_("restore-ui")); });
		}

		~C_FIXTURE()
		{
			m_View.reset();
			m_Page.reset();
			m_History.reset();
			m_PageSave.reset();
			m_PageDrafts.reset();
			m_CardService.reset();
			m_Database.Close();
			this->remove_();
		}

		C_HISTORY_VIEW& View()
		{
			if (!m_View)
			{
				m_View = std::make_unique<C_HISTORY_VIEW>();
				REQUIRE(m_View->Create(::GetModuleHandleW(nullptr), m_Parent.hwnd(), *m_History, m_Database));
				m_View->SetTimeZoneResolver(&fixed_zone);
				::MoveWindow(m_View->Hwnd(), 0, 0, 800, 700, FALSE);
				::ShowWindow(m_View->Hwnd(), SW_SHOW);
			}
			return(*m_View);
		}

		void DestroyView() { m_View.reset(); }

		// 원본 _save_changed_card: 초안 저장 경로로 리비전 하나를 더 만든다.
		domain::S_CARD Save(const std::string& _sBody, std::int64_t _nClock = 3000)
		{
			const std::string sSuffix = std::to_string(++m_nId);
			app::C_DRAFT_COORDINATOR Drafts(m_DraftStore, 2000,
				[_nClock]() { return(_nClock); }, []() { return(std::int64_t{ 0 }); },
				[]() { return(std::int64_t{ 0 }); },
				[sSuffix]() { return("draft-ui-history-" + sSuffix); });
			app::C_SAVE_COORDINATOR Saver(m_Database, m_Repositories, Drafts,
				[_nClock]() { return(_nClock); }, [this]() { return(this->next_id_("save-ui-history")); });
			const auto Opened = Drafts.OpenCard(this->Card());
			REQUIRE(Opened.Session.has_value());
			REQUIRE(Drafts.UpdateSession(Opened.Session->sDraftId, _sBody, 0).eOutcome == app::E_DRAFT_OUTCOME::Ok);
			const app::S_SAVE_RESULT Result = Saver.Save(Opened.Session->sDraftId);
			REQUIRE(Result.eOutcome == app::E_SAVE_OUTCOME::Saved);
			REQUIRE(Result.Card.has_value());
			return(*Result.Card);
		}

		// 편집기 쪽 시험에 쓰는 실제 문서 페이지다.
		C_DOCUMENT_PAGE& Page()
		{
			if (!m_Page)
			{
				m_CardService = std::make_unique<app::C_CARD_SERVICE>(m_Database, m_Repositories, m_Parser,
					[this]() { return(++m_nPageClock); }, [this]() { return(this->next_id_("card-data")); });
				m_PageDrafts = std::make_unique<app::C_DRAFT_COORDINATOR>(m_DraftStore, 2000,
					[this]() { return(++m_nPageClock); }, [this]() { return(++m_nPageClock); },
					[this]() { return(++m_nPageClock * 1000); }, [this]() { return(this->next_id_("page-draft")); });
				m_PageSave = std::make_unique<app::C_SAVE_COORDINATOR>(m_Database, m_Repositories, *m_PageDrafts,
					[this]() { return(++m_nPageClock); }, [this]() { return(this->next_id_("page-save")); });
				const HWND hLeft = ::CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 0, 0, 320, 480,
					m_Parent.hwnd(), nullptr, ::GetModuleHandleW(nullptr), nullptr);
				const HWND hRight = ::CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 320, 0, 480, 480,
					m_Parent.hwnd(), nullptr, ::GetModuleHandleW(nullptr), nullptr);
				REQUIRE(hLeft != nullptr);
				REQUIRE(hRight != nullptr);
				m_Page = std::make_unique<C_DOCUMENT_PAGE>();
				REQUIRE(m_Page->Init(::GetModuleHandleW(nullptr), hLeft, hRight, m_Database, m_Repositories,
					*m_CardService, *m_PageDrafts, *m_PageSave, WORKSPACE_ID, DOCUMENT_ID,
					[this](HWND) { ++LeavePrompts; return(LeaveChoice); }));
			}
			return(*m_Page);
		}

		// 페이지에서 카드를 열고 편집면 전체를 새 글로 바꿔 더티 세션을 만든다.
		void Edit(const std::wstring& _sText)
		{
			C_DOCUMENT_PAGE& Page = this->Page();
			REQUIRE(Page.RevealCard(CARD_ID));
			REQUIRE(Page.OpenSelectedCard());
			::SendMessageW(Page.EditorHwnd(), EM_SETSEL, 0, -1);
			for (const wchar_t ch : _sText) { ::SendMessageW(Page.EditorHwnd(), WM_CHAR, ch, 1); }
			REQUIRE(Page.HasDirtySession());
		}

		domain::S_CARD Card()
		{
			domain::S_CARD Card;
			REQUIRE(m_Repositories.GetCard(CARD_ID, &Card) == storage::E_REPO_RESULT::Ok);
			return(Card);
		}

		std::vector<domain::S_CARD_REVISION> Revisions()
		{
			std::vector<domain::S_CARD_REVISION> Values;
			REQUIRE(m_Repositories.ListRevisions(CARD_ID, &Values) == storage::E_REPO_RESULT::Ok);
			return(Values);
		}

		void AddEvent(const std::string& _sId, const std::optional<std::string>& _sCardId,
			domain::E_EVENT_TYPE _eType, const std::string& _sDetails)
		{
			domain::S_EDIT_EVENT Event;
			Event.sEventId = _sId;
			Event.sDocumentId = DOCUMENT_ID;
			Event.sCardId = _sCardId;
			Event.eEventType = _eType;
			Event.eSource = domain::E_EVENT_SOURCE::System;
			Event.nOccurredAtUs = 5000;
			Event.sDetailsJson = _sDetails;
			domain::S_EDIT_EVENT Stored;
			REQUIRE(m_Repositories.CreateEvent(Event, &Stored) == storage::E_REPO_RESULT::Ok);
		}

		storage::C_DATABASE& Database() { return(m_Database); }
		TestWindow& Parent() { return(m_Parent); }

		int LeavePrompts{ 0 };
		C_DOCUMENT_PAGE::E_LEAVE_CHOICE LeaveChoice{ C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Cancel };

	private:
		void create_card_()
		{
			domain::S_DOCUMENT Document;
			Document.sId = DOCUMENT_ID;
			Document.sTitle = u8s(u8"이력 UI");
			Document.nCreatedAtUs = 1000;
			Document.nUpdatedAtUs = 1000;
			REQUIRE(m_Repositories.CreateDocument(Document) == storage::E_REPO_RESULT::Ok);
			domain::S_NEW_CAPTURE_OPERATION Operation;
			Operation.sId = "operation-ui-history";
			Operation.sDocumentId = DOCUMENT_ID;
			Operation.eSource = domain::E_CAPTURE_OPERATION_SOURCE::Typing;
			Operation.eSplitPolicy = domain::E_SPLIT_POLICY::Keep;
			Operation.nCreatedAtUs = 2000;
			domain::S_NEW_CARD Card;
			Card.sId = CARD_ID;
			Card.sRevisionId = "revision-ui-initial";
			Card.sEventId = "event-ui-initial";
			Card.nPositionKey = 1024;
			Card.sBody = u8s(u8"첫 줄\n예전 문장");
			Card.eCardSource = domain::E_CARD_SOURCE::Typing;
			Card.eEventSource = domain::E_EVENT_SOURCE::Typing;
			Card.eRevisionSource = domain::E_REVISION_SOURCE::Edit;
			Card.nCreatedAtUs = 2000;
			std::vector<domain::S_CARD> Cards;
			REQUIRE(m_Repositories.CreateCards(Operation, { Card }, &Cards) == storage::E_REPO_RESULT::Ok);
		}

		std::string next_id_(const char* _pszPrefix)
		{
			return(std::string(_pszPrefix) + "-" + std::to_string(++m_nId));
		}

		void remove_() const
		{
			std::error_code Error;
			std::filesystem::remove(m_Path, Error);
			std::filesystem::remove(m_Path.string() + "-wal", Error);
			std::filesystem::remove(m_Path.string() + "-shm", Error);
		}

		std::filesystem::path m_Path;
		storage::C_DATABASE m_Database;
		storage::C_REPOSITORIES m_Repositories;
		app::C_REPOSITORY_DRAFT_STORE m_DraftStore;
		domain::C_PARAGRAPH_PARSER m_Parser;
		TestWindow m_Parent;
		std::unique_ptr<app::C_HISTORY_SERVICE> m_History;
		std::unique_ptr<app::C_CARD_SERVICE> m_CardService;
		std::unique_ptr<app::C_DRAFT_COORDINATOR> m_PageDrafts;
		std::unique_ptr<app::C_SAVE_COORDINATOR> m_PageSave;
		std::unique_ptr<C_DOCUMENT_PAGE> m_Page;
		std::unique_ptr<C_HISTORY_VIEW> m_View;
		std::int64_t m_nPageClock{ 6000 };
		std::uint64_t m_nId{};
		inline static std::atomic<unsigned long> s_nSequence{};
	};

	app::S_SAVE_CONFLICT original_conflict()
	{
		app::S_SAVE_CONFLICT Conflict;
		Conflict.sCardId = CARD_ID;
		Conflict.sBaseRevisionId = "revision-ui-initial";
		Conflict.sCurrentRevisionId = "revision-newer";
		Conflict.sBaseText = u8s(u8"첫 줄\n예전 문장");
		Conflict.sCommittedText = u8s(u8"현재 확정본");
		Conflict.sDraftText = u8s(u8"잔존 draft");
		return(Conflict);
	}

	// 작업 스레드의 diff 를 시험이 놓아 줄 때까지 붙잡는다.
	struct S_GATE
	{
		std::mutex Mutex;
		std::condition_variable Wake;
		bool bOpen{ false };
		std::atomic<int> nEntered{ 0 };
		std::atomic<int> nFinished{ 0 };

		void Open()
		{
			{
				const std::lock_guard Lock(Mutex);
				bOpen = true;
			}
			Wake.notify_all();
		}
	};

	struct S_GATE_GUARD
	{
		std::shared_ptr<S_GATE> pGate;
		~S_GATE_GUARD() { pGate->Open(); }
	};

	C_HISTORY_VIEW::DiffFunction gated_diff(const std::shared_ptr<S_GATE>& _pGate)
	{
		return([_pGate](const std::string& _sBefore, const std::string& _sAfter) {
			++_pGate->nEntered;
			std::unique_lock Lock(_pGate->Mutex);
			_pGate->Wake.wait(Lock, [&] { return(_pGate->bOpen); });
			domain::S_TEXT_DIFF Diff = domain::DiffText(_sBefore, _sAfter);
			++_pGate->nFinished;
			return(Diff);
		});
	}

	// 시험이 만든 창 안에서만 수식 키 상태를 바꾼다(실입력 합성 아님 - 호출 스레드의 키 표).
	class C_MODIFIERS
	{
	public:
		C_MODIFIERS(bool _bControl, bool _bShift)
		{
			::GetKeyboardState(m_Saved);
			BYTE State[256]{};
			std::copy(std::begin(m_Saved), std::end(m_Saved), std::begin(State));
			State[VK_CONTROL] = _bControl ? 0x80 : 0;
			State[VK_SHIFT] = _bShift ? 0x80 : 0;
			State[VK_LBUTTON] = 0;
			::SetKeyboardState(State);
		}
		~C_MODIFIERS() { ::SetKeyboardState(m_Saved); }

	private:
		BYTE m_Saved[256]{};
	};

	bool press(C_HISTORY_VIEW& _View, WPARAM _nKey, bool _bControl = false, bool _bShift = false)
	{
		const C_MODIFIERS Modifiers(_bControl, _bShift);
		MSG Message{};
		Message.hwnd = ::GetFocus();
		Message.message = WM_KEYDOWN;
		Message.wParam = _nKey;
		Message.lParam = 1;
		return(_View.PreTranslateMessage(&Message));
	}

	// 클립보드 관리 도구가 잠깐 쥐고 있을 수 있어 여는 것만 다시 시도한다.
	bool open_clipboard(HWND _hOwner)
	{
		for (int nAttempt = 0; nAttempt < 50; ++nAttempt)
		{
			if (::OpenClipboard(_hOwner)) { return(true); }
			::Sleep(10);
		}
		return(false);
	}

	// 유니코드 글자만 되돌린다. 시험 전의 다른 형식(파일·그림·서식)은 잃는다.
	void restore_clipboard(HWND _hOwner, const std::wstring& _sSaved)
	{
		if (_sSaved.empty() || !open_clipboard(_hOwner)) { return; }
		::EmptyClipboard();
		HGLOBAL hText = ::GlobalAlloc(GMEM_MOVEABLE, (_sSaved.size() + 1) * sizeof(wchar_t));
		std::copy_n(_sSaved.c_str(), _sSaved.size() + 1, static_cast<wchar_t*>(::GlobalLock(hText)));
		::GlobalUnlock(hText);
		::SetClipboardData(CF_UNICODETEXT, hText);
		::CloseClipboard();
	}

	std::wstring clipboard_text(HWND _hOwner)
	{
		std::wstring sText;
		if (!open_clipboard(_hOwner)) { return(sText); }
		if (HANDLE hData = ::GetClipboardData(CF_UNICODETEXT))
		{
			if (const void* pText = ::GlobalLock(hData))
			{
				sText = static_cast<const wchar_t*>(pText);
				::GlobalUnlock(hData);
			}
		}
		::CloseClipboard();
		return(sText);
	}

	// 실제 메시지 상자를 관측하고 닫는다. 활성화는 막아 개발자의 전경 창을 빼앗지 않는다.
	struct S_BOX_PROBE
	{
		enum class E_ACTION { Escape, Command };
		E_ACTION eAction{ E_ACTION::Command };
		WORD nCommand{ 0 };
		int nTicks{ 0 };
		bool bSeen{ false };
		bool bSafetyUsed{ false };
		std::wstring sTitle;
		std::wstring sText;
		WORD nDefault{ 0 };
		// 상자가 떠 있는 동안 관측할 같은 스레드의 다른 창이다. Esc 한 번도 그 창에 보낸다.
		HWND hOther{};
		bool bOtherEnabled{ true };
	};
	S_BOX_PROBE g_Box;

	BOOL CALLBACK find_dialog(HWND _hWnd, LPARAM _lParam)
	{
		wchar_t szClass[16]{};
		::GetClassNameW(_hWnd, szClass, 16);
		if (std::wstring(szClass) == L"#32770" && ::IsWindowVisible(_hWnd))
		{
			*reinterpret_cast<HWND*>(_lParam) = _hWnd;
			return(FALSE);
		}
		return(TRUE);
	}

	void CALLBACK drive_box(HWND, UINT, UINT_PTR, DWORD)
	{
		HWND hDialog{};
		::EnumThreadWindows(::GetCurrentThreadId(), &find_dialog, reinterpret_cast<LPARAM>(&hDialog));
		if (!hDialog) { return; }
		if (!g_Box.bSeen)
		{
			g_Box.bSeen = true;
			g_Box.sTitle = window_text(hDialog);
			g_Box.sText = window_text(::GetDlgItem(hDialog, 0xFFFF));
			const LRESULT nDefault = ::SendMessageW(hDialog, DM_GETDEFID, 0, 0);
			if (HIWORD(nDefault) == DC_HASDEFID) { g_Box.nDefault = LOWORD(nDefault); }
			if (g_Box.hOther)
			{
				g_Box.bOtherEnabled = enabled(g_Box.hOther);
				::PostMessageW(g_Box.hOther, WM_KEYDOWN, VK_ESCAPE, 1);
			}
			if (g_Box.eAction == S_BOX_PROBE::E_ACTION::Escape)
			{
				::PostMessageW(::GetDlgItem(hDialog, IDYES), WM_KEYDOWN, VK_ESCAPE, 1);
			}
			else { ::PostMessageW(hDialog, WM_COMMAND, g_Box.nCommand, 0); }
			return;
		}
		// 안전망: Esc 가 먹지 않으면 [예]로 닫아 시험이 실패로 끝나게 한다.
		if (++g_Box.nTicks == 40)
		{
			g_Box.bSafetyUsed = true;
			::PostMessageW(hDialog, WM_COMMAND, IDYES, 0);
		}
	}

	LRESULT CALLBACK block_activation(int _nCode, WPARAM _wParam, LPARAM _lParam)
	{
		if (_nCode == HCBT_ACTIVATE)
		{
			wchar_t szClass[16]{};
			::GetClassNameW(reinterpret_cast<HWND>(_wParam), szClass, 16);
			if (std::wstring(szClass) == L"#32770") { return(1); }
		}
		return(::CallNextHookEx(nullptr, _nCode, _wParam, _lParam));
	}

	class C_BOX_DRIVER
	{
	public:
		C_BOX_DRIVER(S_BOX_PROBE::E_ACTION _eAction, WORD _nCommand)
		{
			g_Box = S_BOX_PROBE{};
			g_Box.eAction = _eAction;
			g_Box.nCommand = _nCommand;
			m_hHook = ::SetWindowsHookExW(WH_CBT, &block_activation, nullptr, ::GetCurrentThreadId());
			m_nTimer = ::SetTimer(nullptr, 0, 50, &drive_box);
		}
		~C_BOX_DRIVER()
		{
			::KillTimer(nullptr, m_nTimer);
			::UnhookWindowsHookEx(m_hHook);
		}

	private:
		HHOOK m_hHook{};
		UINT_PTR m_nTimer{};
	};

	// 커밋 뒤의 이벤트 목록 조회만 실패시킨다(복구는 성공하고 화면 갱신만 실패한다).
	struct S_RELOAD_BLOCK
	{
		bool bCommitted{ false };
		int nDenied{ 0 };
	};

	int mark_committed(void* _pContext)
	{
		static_cast<S_RELOAD_BLOCK*>(_pContext)->bCommitted = true;
		return(0);
	}

	int deny_events_after_commit(void* _pContext, int _nAction, const char* _pszFirst, const char*, const char*,
		const char*)
	{
		auto* pBlock = static_cast<S_RELOAD_BLOCK*>(_pContext);
		if (pBlock->bCommitted && _nAction == SQLITE_READ && _pszFirst && std::strcmp(_pszFirst, "edit_events") == 0)
		{
			++pBlock->nDenied;
			return(SQLITE_DENY);
		}
		return(SQLITE_OK);
	}

	// 목록이 받은 행 측정 요청 수를 센다.
	LRESULT CALLBACK count_measures(HWND _hWnd, UINT _uMessage, WPARAM _wParam, LPARAM _lParam,
		UINT_PTR _uId, DWORD_PTR _dwCount)
	{
		if (_uMessage == LVM_GETSTRINGWIDTHW || _uMessage == LVM_GETITEMTEXTW)
		{
			++*reinterpret_cast<int*>(_dwCount);
		}
		if (_uMessage == WM_NCDESTROY) { ::RemoveWindowSubclass(_hWnd, &count_measures, _uId); }
		return(::DefSubclassProc(_hWnd, _uMessage, _wParam, _lParam));
	}

	struct S_RICH_POSITION
	{
		LONG nFirstLine{ 0 };
		LONG nStart{ 0 };
		LONG nEnd{ 0 };

		bool operator==(const S_RICH_POSITION&) const = default;
	};

	S_RICH_POSITION rich_position(HWND _hRich)
	{
		CHARRANGE Range{};
		::SendMessageW(_hRich, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&Range));
		return(S_RICH_POSITION{ static_cast<LONG>(::SendMessageW(_hRich, EM_GETFIRSTVISIBLELINE, 0, 0)),
			Range.cpMin, Range.cpMax });
	}
}

// 대응 원본: tests/ui/test_history_view.py::test_history_view_switches_timeline_and_revision_diff_and_restores
TEST_CASE("PLAN-W7-0031 history view switches timeline and revision diff and restores",
	"[W7-history][PLAN-W7-0031][WTL-CAP-FI-101][WTL-CAP-FI-102][WTL-CAP-FI-104][WTL-CAP-FI-106]")
{
	C_FIXTURE Fixture;
	const domain::S_CARD Changed = Fixture.Save(u8s(u8"첫 줄\n새 문장"));
	C_HISTORY_VIEW& View = Fixture.View();
	REQUIRE(View.SetDocument(DOCUMENT_ID));
	REQUIRE(View.SetCard(CARD_ID));

	CHECK(tab_text(View.TabHwnd(), 0) == L"문서 이벤트");
	CHECK(tab_text(View.TabHwnd(), 1) == L"카드 리비전");
	CHECK(ListView_GetItemCount(View.EventListHwnd()) == 2);
	REQUIRE(ListView_GetItemCount(View.RevisionListHwnd()) == 2);
	const std::wstring sRole = window_text(View.RoleLabelHwnd());
	CHECK(contains(sRole, L"실행 취소"));
	CHECK(contains(sRole, L"영구 이력"));

	select_rows(View.RevisionListHwnd(), { 0, 1 }, 0);
	CHECK(contains(rich_text(View.DiffHwnd()), L"- 예전 문장"));
	CHECK(contains(rich_text(View.DiffHwnd()), L"+ 새 문장"));

	select_rows(View.RevisionListHwnd(), { 1 }, 1);
	REQUIRE(enabled(View.RestoreButtonHwnd()));
	app::S_RESTORE_RESULT Result;
	std::wstring sError;
	REQUIRE(View.RestoreSelected(&Result, &sError));

	CHECK(Result.Revision.sParentRevisionId == Changed.sCurrentRevisionId);
	CHECK(Result.Card.sBody == u8s(u8"첫 줄\n예전 문장"));
	CHECK(ListView_GetItemCount(View.RevisionListHwnd()) == 3);
	CHECK(ListView_GetItemCount(View.EventListHwnd()) == 3);
	// 갱신 뒤에는 새 복구 리비전이 현재다.
	CHECK(row_text(View.RevisionListHwnd(), 0) ==
		L"현재 · r" + std::to_wstring(Result.Revision.nEventSeq) + L" · 복구 · " + TIME_TEXT);
	CHECK(ListView_GetNextItem(View.RevisionListHwnd(), -1, LVNI_FOCUSED) == 0);
	CHECK(rich_text(View.PreviewHwnd()) == L"첫 줄\r예전 문장");
	CHECK(window_text(View.SelectionLabelHwnd()) == PICK_TWO);
	CHECK_FALSE(enabled(View.RestoreButtonHwnd()));
}

// 대응 원본: tests/ui/test_history_view.py::test_history_restore_stops_when_destructive_preflight_keeps_editing
TEST_CASE("PLAN-W6-0038 history restore stops when destructive preflight keeps editing",
	"[W6-history][PLAN-W6-0038][WTL-CAP-FI-106]")
{
	C_FIXTURE Fixture;
	Fixture.Save(u8s(u8"첫 줄\n새 문장"));
	Fixture.Edit(L"계속 편집할 미저장 본문");
	// 원본 save_current -> False: 리비전 삽입을 막아 저장을 실패시킨다.
	REQUIRE(Fixture.Database().Execute(
		"CREATE TRIGGER block_revision BEFORE INSERT ON card_revisions BEGIN SELECT RAISE(ABORT, 'blocked'); END"));
	Fixture.LeaveChoice = C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Cancel;
	C_HISTORY_VIEW& View = Fixture.View();
	View.SetDestructivePreflight(MakeHistoryLeavePreflight(Fixture.Page()));
	REQUIRE(View.SetCard(CARD_ID));
	select_rows(View.RevisionListHwnd(), { 1 }, 1);
	const std::size_t nRevisions = Fixture.Revisions().size();

	std::wstring sError;
	REQUIRE_FALSE(View.RestoreSelected(nullptr, &sError));

	CHECK(contains(sError, L"취소"));
	CHECK(sError == L"계속 편집을 선택해 이력 복구를 취소했습니다.");
	CHECK(Fixture.LeavePrompts == 1);
	CHECK(Fixture.Revisions().size() == nRevisions);
	CHECK(Fixture.Page().HasDirtySession());
}

// 대응 원본: tests/ui/test_history_view.py::test_history_restore_auto_saves_dirty_editor_before_restore
TEST_CASE("PLAN-W6-0039 history restore auto saves dirty editor before restore",
	"[W6-history][PLAN-W6-0039][WTL-CAP-FI-106]")
{
	C_FIXTURE Fixture;
	const std::string sInitialBody = Fixture.Card().sBody;
	Fixture.Save(u8s(u8"첫 줄\n새 문장"));
	Fixture.Edit(L"이력 복원 전에 자동 저장할 본문");
	C_HISTORY_VIEW& View = Fixture.View();
	View.SetDestructivePreflight(MakeHistoryLeavePreflight(Fixture.Page()));
	REQUIRE(View.SetCard(CARD_ID));
	select_rows(View.RevisionListHwnd(), { 1 }, 1);
	const std::size_t nRevisions = Fixture.Revisions().size();

	app::S_RESTORE_RESULT Result;
	std::wstring sError;
	REQUIRE(View.RestoreSelected(&Result, &sError));

	// 정상 저장이면 닫기 선택을 묻지 않는다(원본 fail_close_dialog).
	CHECK(Fixture.LeavePrompts == 0);
	const auto Revisions = Fixture.Revisions();
	CHECK(Revisions.size() == nRevisions + 2);
	CHECK(std::any_of(Revisions.begin(), Revisions.end(), [](const domain::S_CARD_REVISION& _Revision) {
		return(_Revision.sBody == u8s(u8"이력 복원 전에 자동 저장할 본문"));
	}));
	CHECK(Result.Card.sBody == sInitialBody);
	CHECK(Result.Revision.sParentRevisionId.has_value());
	CHECK(ListView_GetItemCount(View.RevisionListHwnd()) == static_cast<int>(nRevisions + 2));
}

// 대응 원본: tests/ui/test_history_view.py::test_save_conflict_signal_uses_same_committed_draft_comparison_area
TEST_CASE("PLAN-W6-0040 save conflict uses the same committed draft comparison area",
	"[W6-history][PLAN-W6-0040]")
{
	C_FIXTURE Fixture;
	C_HISTORY_VIEW& View = Fixture.View();
	View.SetAsyncDiffThreshold(1);
	REQUIRE(View.SetDocument(DOCUMENT_ID));
	REQUIRE(View.SetCard(CARD_ID));

	View.ShowSaveConflict(original_conflict());

	REQUIRE(wait_until([&] { return(contains(rich_text(View.DiffHwnd()), L"+ 잔존 draft")); }, 2000ms));
	CHECK(::IsWindowVisible(View.NoticeHwnd()));
	CHECK(contains(window_text(View.NoticeHwnd()), L"저장을 중단"));
	CHECK(contains(rich_text(View.PreviewHwnd()), L"[현재 확정본]"));
	CHECK(rich_text(View.PreviewHwnd()) ==
		L"[draft 기준 리비전]\r첫 줄\r예전 문장\r\r[현재 확정본]\r현재 확정본");
	CHECK(contains(rich_text(View.DiffHwnd()), L"- 현재 확정본"));
	CHECK(contains(rich_text(View.DiffHwnd()), L"+ 잔존 draft"));
	CHECK(window_text(View.SelectionLabelHwnd()) == L"draft 기준: revision-ui-initial · 현재: revision-newer");
	CHECK(View.ActiveTab() == C_HISTORY_VIEW::TAB_REVISIONS);
	CHECK(shown(View.RevisionListHwnd()));
	CHECK_FALSE(shown(View.EventListHwnd()));
	CHECK_FALSE(enabled(View.RestoreButtonHwnd()));

	// 선택을 바꿔도 안내는 남고(원본은 복구만 숨긴다) 버튼은 선택 규칙으로 돌아온다.
	Fixture.Save(u8s(u8"첫 줄\n새 문장"));
	REQUIRE(View.Refresh());
	select_rows(View.RevisionListHwnd(), { 1 }, 1);
	CHECK(shown(View.NoticeHwnd()));
	CHECK(enabled(View.RestoreButtonHwnd()));

	// 리비전 ID 가 없으면 '없음' 이다.
	app::S_SAVE_CONFLICT Empty = original_conflict();
	Empty.sBaseRevisionId.reset();
	Empty.sCurrentRevisionId = std::string();
	View.ShowSaveConflict(Empty);
	CHECK(window_text(View.SelectionLabelHwnd()) == L"draft 기준: 없음 · 현재: 없음");
	CHECK_FALSE(enabled(View.RestoreButtonHwnd()));
}

TEST_CASE("history view lists keep the original text order and empty states",
	"[W7-history][history-view][WTL-CAP-FI-101][WTL-CAP-FI-102][WTL-CAP-FI-103]")
{
	C_FIXTURE Fixture;
	Fixture.Save(u8s(u8"첫 줄\n새 문장"));
	C_HISTORY_VIEW& View = Fixture.View();

	CHECK(window_text(View.SelectionLabelHwnd()) == L"이벤트 또는 리비전을 선택하세요.");
	CHECK(window_text(View.RestoreButtonHwnd()) == L"선택 리비전 복구");
	CHECK_FALSE(enabled(View.RestoreButtonHwnd()));
	CHECK_FALSE(shown(View.NoticeHwnd()));
	CHECK(shown(View.PreviewPlaceholderHwnd()));
	CHECK(shown(View.DiffPlaceholderHwnd()));
	CHECK(window_text(View.PreviewPlaceholderHwnd()) == L"선택한 리비전의 전체 문자열 미리보기");
	CHECK(window_text(View.DiffPlaceholderHwnd()) == L"두 리비전을 선택하면 차이를 표시합니다.");
	CHECK(View.ActiveTab() == C_HISTORY_VIEW::TAB_EVENTS);

	REQUIRE(View.SetDocument(DOCUMENT_ID));
	// 최신이 위다.
	CHECK(row_text(View.EventListHwnd(), 0) == TIME_TEXT + L"  카드 card-ui-history 수정 · 편집");
	CHECK(row_text(View.EventListHwnd(), 1) == TIME_TEXT + L"  카드 card-ui-history 생성 · 직접 입력");
	CHECK(ListView_GetNextItem(View.EventListHwnd(), -1, LVNI_FOCUSED) == -1);
	CHECK(ListView_GetSelectedCount(View.EventListHwnd()) == 0);

	// 대기 카드는 id 만 기억하고 refresh 가 목록을 만든다.
	View.SetPendingCard(CARD_ID);
	CHECK(ListView_GetItemCount(View.RevisionListHwnd()) == 0);
	REQUIRE(View.Refresh());
	const auto Revisions = Fixture.Revisions();
	REQUIRE(ListView_GetItemCount(View.RevisionListHwnd()) == 2);
	CHECK(row_text(View.RevisionListHwnd(), 0) ==
		L"현재 · r" + std::to_wstring(Revisions[1].nEventSeq) + L" · 편집 · " + TIME_TEXT);
	CHECK(row_text(View.RevisionListHwnd(), 1) ==
		L"r" + std::to_wstring(Revisions[0].nEventSeq) + L" · 편집 · " + TIME_TEXT);
	CHECK(ListView_GetNextItem(View.RevisionListHwnd(), -1, LVNI_FOCUSED) == 0);
	CHECK(ListView_GetSelectedCount(View.RevisionListHwnd()) == 1);
	CHECK(rich_text(View.PreviewHwnd()) == L"첫 줄\r새 문장");
	CHECK_FALSE(shown(View.PreviewPlaceholderHwnd()));
	CHECK_FALSE(enabled(View.RestoreButtonHwnd()));
	CHECK(window_text(View.SelectionLabelHwnd()) == PICK_TWO);

	// 없는 카드·문서는 목록을 바꾸지 않는다.
	CHECK_FALSE(View.SetCard("card-missing"));
	CHECK(ListView_GetItemCount(View.RevisionListHwnd()) == 2);
	CHECK_FALSE(View.SetDocument("document-missing"));
	CHECK(ListView_GetItemCount(View.EventListHwnd()) == 2);
}

TEST_CASE("history view selection rules drive restore button diff and colors",
	"[W7-history][history-view][WTL-CAP-FI-102][WTL-CAP-FI-103][WTL-CAP-FI-104][WTL-CAP-RE-016]")
{
	C_FIXTURE Fixture;
	Fixture.Save(u8s(u8"첫 줄\n새 문장"));
	Fixture.Save(u8s(u8"첫 줄\n셋째 문장"));
	C_HISTORY_VIEW& View = Fixture.View();
	REQUIRE(View.SetCard(CARD_ID));
	const HWND hList = View.RevisionListHwnd();
	const auto Revisions = Fixture.Revisions();
	const std::wstring sOld = L"r" + std::to_wstring(Revisions[0].nEventSeq);
	const std::wstring sNew = L"r" + std::to_wstring(Revisions[2].nEventSeq);

	select_rows(hList, { 2 }, 2);
	CHECK(enabled(View.RestoreButtonHwnd()));
	CHECK(rich_text(View.PreviewHwnd()) == L"첫 줄\r예전 문장");
	CHECK(rich_text(View.DiffHwnd()).empty());
	CHECK(shown(View.DiffPlaceholderHwnd()));

	// 두 개: 누른 순서·현재 행과 무관하게 옛것 -> 새것이다.
	select_rows(hList, { 0, 2 }, 0);
	CHECK(window_text(View.SelectionLabelHwnd()) == sOld + L" → " + sNew);
	CHECK(rich_text(View.DiffHwnd()) == L"  첫 줄\r- 예전 문장+ 셋째 문장");
	CHECK_FALSE(shown(View.DiffPlaceholderHwnd()));
	// 버튼은 선택 수가 아니라 현재 행을 본다.
	CHECK_FALSE(enabled(View.RestoreButtonHwnd()));
	select_rows(hList, { 0, 2 }, 2);
	CHECK(enabled(View.RestoreButtonHwnd()));

	select_rows(hList, { 0, 1, 2 }, 2);
	CHECK(window_text(View.SelectionLabelHwnd()) == PICK_TWO);
	CHECK(rich_text(View.DiffHwnd()).empty());

	// 줄 단위 삭제·삽입은 글자색까지, 바뀐 글자는 배경만 칠한다.
	app::S_SAVE_CONFLICT Conflict = original_conflict();
	Conflict.sCommittedText = u8s(u8"같음\n지움\n");
	Conflict.sDraftText = u8s(u8"같음\n");
	View.ShowSaveConflict(Conflict);
	REQUIRE(rich_text(View.DiffHwnd()) == L"  같음\r- 지움\r");
	CHARFORMAT2W Delete = format_at(View.DiffHwnd(), L"- 지움");
	CHECK(Delete.crBackColor == RGB(0xff, 0xd7, 0xd5));
	CHECK(Delete.crTextColor == RGB(0x8b, 0x00, 0x00));
	CHECK((format_at(View.DiffHwnd(), L"  같음").dwEffects & CFE_AUTOBACKCOLOR) != 0);

	Conflict.sCommittedText = u8s(u8"같음\n");
	Conflict.sDraftText = u8s(u8"같음\n추가\n");
	View.ShowSaveConflict(Conflict);
	REQUIRE(rich_text(View.DiffHwnd()) == L"  같음\r+ 추가\r");
	const CHARFORMAT2W Insert = format_at(View.DiffHwnd(), L"+ 추가");
	CHECK(Insert.crBackColor == RGB(0xd8, 0xf5, 0xd0));
	CHECK(Insert.crTextColor == RGB(0x14, 0x5a, 0x14));

	Conflict.sCommittedText = u8s(u8"예전 문장");
	Conflict.sDraftText = u8s(u8"새 문장");
	View.ShowSaveConflict(Conflict);
	REQUIRE(rich_text(View.DiffHwnd()) == L"- 예전 문장+ 새 문장");
	const CHARFORMAT2W Changed = format_at(View.DiffHwnd(), L"- 예전", 2);
	CHECK(Changed.crBackColor == RGB(0xff, 0xd7, 0xd5));
	CHECK(Changed.crTextColor == View.Palette().nText);
	CHECK((format_at(View.DiffHwnd(), L" 문장").dwEffects & CFE_AUTOBACKCOLOR) != 0);
	CHECK(format_at(View.DiffHwnd(), L"+ 새", 2).crBackColor == RGB(0xd8, 0xf5, 0xd0));
}

TEST_CASE("history view event selection compares parent and revision",
	"[W7-history][history-view][WTL-CAP-FI-101]")
{
	C_FIXTURE Fixture;
	Fixture.Save(u8s(u8"첫 줄\n새 문장"));
	Fixture.AddEvent("event-move", CARD_ID, domain::E_EVENT_TYPE::Move, u8s(u8"{\"이동\":1}"));
	Fixture.AddEvent("event-document", std::nullopt, domain::E_EVENT_TYPE::Update, u8s(u8"{\"제목\":\"값\"}"));
	C_HISTORY_VIEW& View = Fixture.View();
	REQUIRE(View.SetDocument(DOCUMENT_ID));
	REQUIRE(View.SetCard(CARD_ID));
	select_rows(View.RevisionListHwnd(), { 1 }, 1);
	REQUIRE(enabled(View.RestoreButtonHwnd()));
	const HWND hList = View.EventListHwnd();
	REQUIRE(ListView_GetItemCount(hList) == 4);
	CHECK(row_text(hList, 0) == TIME_TEXT + L"  문서 수정 · 시스템");
	CHECK(row_text(hList, 1) == TIME_TEXT + L"  카드 card-ui-history 이동 · 시스템");

	select_rows(hList, { 2 }, 2);
	CHECK(window_text(View.SelectionLabelHwnd()) == row_text(hList, 2));
	CHECK(rich_text(View.PreviewHwnd()) == L"첫 줄\r새 문장");
	CHECK(rich_text(View.DiffHwnd()) == L"  첫 줄\r- 예전 문장+ 새 문장");

	// 부모가 없는 생성 이벤트는 빈 본문과 비교한다.
	select_rows(hList, { 3 }, 3);
	CHECK(rich_text(View.DiffHwnd()) == L"+ 첫 줄\r+ 예전 문장");

	// 대응 리비전이 없는 카드 이벤트와 문서 이벤트는 세부 JSON 을 보이고 차이를 지운다.
	select_rows(hList, { 1 }, 1);
	CHECK(rich_text(View.PreviewHwnd()) == L"{\"이동\":1}");
	CHECK(rich_text(View.DiffHwnd()).empty());
	select_rows(hList, { 0 }, 0);
	CHECK(rich_text(View.PreviewHwnd()) == L"{\"제목\":\"값\"}");
	CHECK(rich_text(View.DiffHwnd()).empty());

	// 이벤트 선택은 복구 버튼과 리비전 선택을 건드리지 않는다.
	CHECK(enabled(View.RestoreButtonHwnd()));
	CHECK(ListView_GetNextItem(View.RevisionListHwnd(), -1, LVNI_FOCUSED) == 1);
}

TEST_CASE("history view async diff keeps the original supersede and stale rules",
	"[W7-history][history-view][WTL-CAP-FI-105][WTL-CAP-PL-018][WTL-CAP-PL-019]")
{
	C_FIXTURE Fixture;
	Fixture.Save(u8s(u8"첫 줄\n새 문장"));
	C_HISTORY_VIEW& View = Fixture.View();
	const std::wstring sPending = L"대용량 차이를 계산하는 중…";

	app::S_SAVE_CONFLICT Conflict = original_conflict();
	Conflict.sCommittedText = "abc";
	Conflict.sDraftText = "abd";
	// 임계값 미만은 그 자리에서, 같으면 작업 스레드에서 계산한다.
	View.SetAsyncDiffThreshold(7);
	View.ShowSaveConflict(Conflict);
	CHECK(rich_text(View.DiffHwnd()) == L"- abc+ abd");
	View.SetAsyncDiffThreshold(6);
	View.ShowSaveConflict(Conflict);
	CHECK(rich_text(View.DiffHwnd()) == sPending);
	REQUIRE(wait_until([&] { return(rich_text(View.DiffHwnd()) == L"- abc+ abd"); }, 2000ms));

	auto pGate = std::make_shared<S_GATE>();
	const S_GATE_GUARD Guard{ pGate };
	View.SetDiffFunction(gated_diff(pGate));
	View.SetAsyncDiffThreshold(1);
	Conflict.sDraftText = u8s(u8"첫째");
	View.ShowSaveConflict(Conflict);
	REQUIRE(wait_until([&] { return(pGate->nEntered == 1); }, 2000ms));
	Conflict.sDraftText = u8s(u8"둘째");
	View.ShowSaveConflict(Conflict);
	CHECK(rich_text(View.DiffHwnd()) == sPending);
	pGate->Open();
	REQUIRE(wait_until([&] { return(contains(rich_text(View.DiffHwnd()), L"둘째")); }, 2000ms));
	drain_messages();
	CHECK_FALSE(contains(rich_text(View.DiffHwnd()), L"첫째"));

	// 뒤에 온 동기 계산은 계산 중이던 결과에 덮이지 않는다.
	auto pSlow = std::make_shared<S_GATE>();
	const S_GATE_GUARD SlowGuard{ pSlow };
	View.SetDiffFunction(gated_diff(pSlow));
	Conflict.sDraftText = u8s(u8"셋째");
	View.ShowSaveConflict(Conflict);
	REQUIRE(wait_until([&] { return(pSlow->nEntered == 1); }, 2000ms));
	View.SetDiffFunction([](const std::string& _sBefore, const std::string& _sAfter) {
		return(domain::DiffText(_sBefore, _sAfter));
	});
	View.SetAsyncDiffThreshold(C_HISTORY_VIEW::ASYNC_DIFF_BYTES);
	Conflict.sDraftText = u8s(u8"넷째");
	View.ShowSaveConflict(Conflict);
	CHECK(contains(rich_text(View.DiffHwnd()), L"넷째"));
	pSlow->Open();
	REQUIRE(wait_until([&] { return(pSlow->nFinished == 1); }, 2000ms));
	CHECK_FALSE(wait_until([&] { return(contains(rich_text(View.DiffHwnd()), L"셋째")); }, 200ms));
	View.SetAsyncDiffThreshold(1);

	// 원본의 clear() 는 세대를 올리지 않아 계산 중이던 결과가 다시 나타난다.
	auto pLate = std::make_shared<S_GATE>();
	const S_GATE_GUARD LateGuard{ pLate };
	View.SetDiffFunction(gated_diff(pLate));
	REQUIRE(View.SetCard(CARD_ID));
	REQUIRE(View.Refresh());
	select_rows(View.RevisionListHwnd(), { 0, 1 }, 0);
	REQUIRE(rich_text(View.DiffHwnd()) == sPending);
	select_rows(View.RevisionListHwnd(), { 0 }, 0);
	CHECK(rich_text(View.DiffHwnd()).empty());
	pLate->Open();
	CHECK(wait_until([&] { return(contains(rich_text(View.DiffHwnd()), L"+ 새 문장")); }, 2000ms));

	View.SetDiffFunction([](const std::string&, const std::string&) -> domain::S_TEXT_DIFF {
		throw std::runtime_error("boom");
	});
	View.ShowSaveConflict(Conflict);
	CHECK(wait_until([&] { return(rich_text(View.DiffHwnd()) == L"차이 계산 실패: boom"); }, 2000ms));

	// 계산 중에 창을 없애도 작업 스레드는 조용히 끝난다.
	auto pLeft = std::make_shared<S_GATE>();
	const S_GATE_GUARD LeftGuard{ pLeft };
	View.SetDiffFunction(gated_diff(pLeft));
	View.ShowSaveConflict(Conflict);
	REQUIRE(wait_until([&] { return(pLeft->nEntered == 1); }, 2000ms));
	Fixture.DestroyView();
	pLeft->Open();
	CHECK(wait_until([&] { return(pLeft->nFinished == 1); }, 2000ms));
}

TEST_CASE("history view keyboard focus and back request", "[W7-history][history-view]")
{
	C_FIXTURE Fixture;
	Fixture.Save(u8s(u8"첫 줄\n새 문장"));
	C_HISTORY_VIEW& View = Fixture.View();
	REQUIRE(View.SetDocument(DOCUMENT_ID));
	REQUIRE(View.SetCard(CARD_ID));
	const C_MODIFIERS Idle(false, false);

	::SetFocus(View.Hwnd());
	CHECK(::GetFocus() == View.TabHwnd());

	// 버튼이 꺼져 있으면 건너뛴다. 현재 행이 없는 목록은 포커스를 받으며 첫 행을 현재로 삼는다.
	REQUIRE(press(View, VK_TAB));
	CHECK(::GetFocus() == View.EventListHwnd());
	CHECK(ListView_GetNextItem(View.EventListHwnd(), -1, LVNI_FOCUSED) == 0);
	CHECK(ListView_GetSelectedCount(View.EventListHwnd()) == 0);
	CHECK(window_text(View.SelectionLabelHwnd()) == row_text(View.EventListHwnd(), 0));
	REQUIRE(press(View, VK_TAB));
	CHECK(::GetFocus() == View.PreviewHwnd());
	REQUIRE(press(View, VK_TAB));
	CHECK(::GetFocus() == View.DiffHwnd());
	REQUIRE(press(View, VK_TAB));
	CHECK(::GetFocus() == View.TabHwnd());
	REQUIRE(press(View, VK_TAB, false, true));
	CHECK(::GetFocus() == View.DiffHwnd());

	// Ctrl+Tab: 목록에 있던 포커스는 새 탭의 목록으로 간다.
	::SetFocus(View.EventListHwnd());
	REQUIRE(press(View, VK_TAB, true));
	CHECK(View.ActiveTab() == C_HISTORY_VIEW::TAB_REVISIONS);
	CHECK(::GetFocus() == View.RevisionListHwnd());
	::SetFocus(View.TabHwnd());
	REQUIRE(press(View, VK_TAB, true));
	CHECK(View.ActiveTab() == C_HISTORY_VIEW::TAB_EVENTS);
	CHECK(::GetFocus() == View.TabHwnd());
	::SetFocus(View.PreviewHwnd());
	CHECK_FALSE(press(View, VK_TAB, true));
	View.SetActiveTab(C_HISTORY_VIEW::TAB_REVISIONS);

	// Ctrl+A / Ctrl+C.
	::SetFocus(View.RevisionListHwnd());
	REQUIRE(press(View, 'A', true));
	drain_messages();
	CHECK(ListView_GetSelectedCount(View.RevisionListHwnd()) == 2);
	CHECK(contains(window_text(View.SelectionLabelHwnd()), L" → "));
	const std::wstring sSaved = clipboard_text(Fixture.Parent().hwnd());
	REQUIRE(press(View, 'C', true));
	CHECK(clipboard_text(Fixture.Parent().hwnd()) == row_text(View.RevisionListHwnd(), 0));
	restore_clipboard(Fixture.Parent().hwnd(), sSaved);

	// 포커스를 가진 복구 버튼이 꺼지면 미리보기로 간다.
	select_rows(View.RevisionListHwnd(), { 1 }, 1);
	::SetFocus(View.RevisionListHwnd());
	REQUIRE(press(View, VK_TAB));
	REQUIRE(::GetFocus() == View.RestoreButtonHwnd());
	select_rows(View.RevisionListHwnd(), { 0 }, 0);
	CHECK(::GetFocus() == View.PreviewHwnd());

	// Esc / Alt+Left: 콜백이 있을 때만 소비한다.
	CHECK_FALSE(press(View, VK_ESCAPE));
	int nBack = 0;
	View.SetBackRequest([&] { ++nBack; });
	CHECK(press(View, VK_ESCAPE));
	CHECK(nBack == 1);
	CHECK_FALSE(press(View, VK_ESCAPE, true));
	MSG Alt{};
	Alt.hwnd = View.PreviewHwnd();
	Alt.message = WM_SYSKEYDOWN;
	Alt.wParam = VK_LEFT;
	Alt.lParam = 1 | (1 << 29);
	CHECK(View.PreTranslateMessage(&Alt));
	CHECK(nBack == 2);
	// 화면 밖 메시지와 숨긴 화면은 건드리지 않는다.
	Alt.hwnd = Fixture.Parent().hwnd();
	CHECK_FALSE(View.PreTranslateMessage(&Alt));
	::ShowWindow(View.Hwnd(), SW_HIDE);
	Alt.hwnd = View.PreviewHwnd();
	CHECK_FALSE(View.PreTranslateMessage(&Alt));
	CHECK(nBack == 2);
}

TEST_CASE("history view restore confirm failure paths and callbacks",
	"[W7-history][history-view][WTL-CAP-FI-106]")
{
	C_FIXTURE Fixture;
	Fixture.Save(u8s(u8"첫 줄\n새 문장"));
	C_HISTORY_VIEW& View = Fixture.View();
	std::vector<std::wstring> Confirms;
	std::vector<std::wstring> Notices;
	std::vector<std::wstring> Failures;
	std::vector<std::string> Restored;
	bool bAnswer = false;
	View.SetRestoreConfirm([&](HWND _hOwner, const std::wstring& _sTitle, const std::wstring& _sText) {
		CHECK(_hOwner == Fixture.Parent().hwnd());
		Confirms.push_back(_sTitle + L"|" + _sText);
		return(bAnswer);
	});
	View.SetFailureNotice([&](HWND, const std::wstring& _sTitle, const std::wstring& _sText) {
		Notices.push_back(_sTitle + L"|" + _sText);
	});
	View.SetRestoreFailed([&](const std::wstring& _sText) { Failures.push_back(_sText); });
	View.SetCardRestored([&](const domain::S_CARD& _Card) { Restored.push_back(_Card.sBody); });

	std::wstring sError;
	CHECK_FALSE(View.RestoreSelected(nullptr, &sError));
	CHECK(sError == L"복구할 카드가 선택되지 않았습니다.");
	REQUIRE(View.SetCard(CARD_ID));
	ListView_SetItemState(View.RevisionListHwnd(), -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
	drain_messages();
	CHECK_FALSE(View.RestoreSelected(nullptr, &sError));
	CHECK(sError == L"복구할 리비전이 선택되지 않았습니다.");
	// core 의 CP949 문구가 깨지지 않고 올라온다.
	select_rows(View.RevisionListHwnd(), { 0 }, 0);
	CHECK_FALSE(View.RestoreSelected(nullptr, &sError));
	CHECK(sError == L"현재 리비전은 복구 대상이 될 수 없습니다.");

	select_rows(View.RevisionListHwnd(), { 1 }, 1);
	const auto click = [&] {
		::SendMessageW(View.RestoreButtonHwnd(), BM_CLICK, 0, 0);
		drain_messages();
	};
	click();
	REQUIRE(Confirms.size() == 1);
	CHECK(Confirms[0] == L"과거 리비전 복구|현재 상태를 보존하고 선택한 본문을 새 리비전으로 복구할까요?");
	CHECK(Fixture.Revisions().size() == 2);
	CHECK(Restored.empty());
	CHECK(Failures.empty());

	bAnswer = true;
	View.SetDestructivePreflight([] { return(false); });
	click();
	REQUIRE(Failures.size() == 1);
	CHECK(Failures[0] == L"계속 편집을 선택해 이력 복구를 취소했습니다.");
	REQUIRE(Notices.size() == 1);
	CHECK(Notices[0] == L"복구 실패|" + Failures[0]);
	CHECK(Fixture.Revisions().size() == 2);
	View.SetDestructivePreflight({});

	// SQLite 의 UTF-8 문구.
	REQUIRE(Fixture.Database().Execute(u8s(
		u8"CREATE TRIGGER block_revision BEFORE INSERT ON card_revisions BEGIN SELECT RAISE(ABORT, '차단됨'); END")));
	click();
	REQUIRE(Failures.size() == 2);
	CHECK(contains(Failures[1], L"차단됨"));
	CHECK(Fixture.Revisions().size() == 2);
	REQUIRE(Fixture.Database().Execute("DROP TRIGGER block_revision"));

	// 성공: 안내를 숨기고 다시 읽은 뒤 한 번 알린다.
	View.ShowSaveConflict(original_conflict());
	REQUIRE(shown(View.NoticeHwnd()));
	select_rows(View.RevisionListHwnd(), { 1 }, 1);
	click();
	REQUIRE(Restored.size() == 1);
	CHECK(Restored[0] == u8s(u8"첫 줄\n예전 문장"));
	CHECK_FALSE(shown(View.NoticeHwnd()));
	CHECK(ListView_GetItemCount(View.RevisionListHwnd()) == 3);
	CHECK(Failures.size() == 2);

	// 지워진 카드: 원본 KeyError 의 str() 처럼 따옴표가 붙는다.
	REQUIRE(Fixture.Database().Execute("UPDATE cards SET deleted_at_us = 9000 WHERE id = 'card-ui-history'"));
	select_rows(View.RevisionListHwnd(), { 2 }, 2);
	CHECK_FALSE(View.RestoreSelected(nullptr, &sError));
	CHECK(sError == L"'활성 카드가 아닙니다: card-ui-history'");
}

TEST_CASE("history view default confirm and failure boxes follow the original buttons",
	"[W7-history][history-view][WTL-CAP-FI-106]")
{
	C_FIXTURE Fixture;
	const auto Confirm = MakeHistoryRestoreConfirm();
	{
		// Esc 는 [아니오]다. 기본 버튼은 [예]다.
		const C_BOX_DRIVER Driver(S_BOX_PROBE::E_ACTION::Escape, 0);
		const bool bYes = Confirm(Fixture.Parent().hwnd(), L"과거 리비전 복구", L"질문 본문");
		CHECK_FALSE(bYes);
		CHECK(g_Box.bSeen);
		CHECK_FALSE(g_Box.bSafetyUsed);
		CHECK(g_Box.sTitle == L"과거 리비전 복구");
		CHECK(g_Box.sText == L"질문 본문");
		CHECK(g_Box.nDefault == IDYES);
	}
	{
		const C_BOX_DRIVER Driver(S_BOX_PROBE::E_ACTION::Command, IDYES);
		CHECK(Confirm(Fixture.Parent().hwnd(), L"과거 리비전 복구", L"질문 본문"));
	}
	{
		const C_BOX_DRIVER Driver(S_BOX_PROBE::E_ACTION::Command, IDOK);
		MakeHistoryFailureNotice()(Fixture.Parent().hwnd(), L"복구 실패", L"사유");
		CHECK(g_Box.bSeen);
		CHECK(g_Box.sTitle == L"복구 실패");
		CHECK(g_Box.sText == L"사유");
	}
}

TEST_CASE("history view layout palette and literal text rendering",
	"[W7-history][history-view][WTL-CAP-RE-016]")
{
	C_FIXTURE Fixture;
	C_HISTORY_VIEW& View = Fixture.View();
	const auto area = [&](HWND _hWnd) {
		RECT Area{};
		::GetWindowRect(_hWnd, &Area);
		::MapWindowPoints(nullptr, View.Hwnd(), reinterpret_cast<POINT*>(&Area), 2);
		return(Area);
	};
	const auto height = [&](HWND _hWnd) { const RECT Area = area(_hWnd); return(Area.bottom - Area.top); };

	RECT Client{};
	::GetClientRect(View.Hwnd(), &Client);
	const RECT Tab = area(View.TabHwnd());
	const RECT Button = area(View.RestoreButtonHwnd());
	const RECT Preview = area(View.PreviewHwnd());
	const RECT Diff = area(View.DiffHwnd());
	CHECK(area(View.RoleLabelHwnd()).bottom <= Tab.top);
	CHECK(Tab.bottom <= Button.top);
	CHECK(Button.bottom <= Preview.top);
	CHECK(Preview.bottom <= Diff.top);
	CHECK(Diff.bottom <= Client.bottom);
	CHECK(Button.right == Diff.right);
	// 원본 stretch: 탭 1, 미리보기 1, 차이 2.
	CHECK(std::abs(static_cast<int>(height(View.TabHwnd()) - height(View.PreviewHwnd()))) <= 3);
	CHECK(std::abs(static_cast<int>(height(View.DiffHwnd()) - 2 * height(View.PreviewHwnd()))) <= 2);
	const RECT List = area(View.EventListHwnd());
	CHECK(List.left >= Tab.left);
	CHECK(List.top > Tab.top);
	CHECK(List.bottom <= Tab.bottom);

	const LONG nTabTop = Tab.top;
	View.ShowSaveConflict(original_conflict());
	CHECK(area(View.NoticeHwnd()).bottom <= area(View.RoleLabelHwnd()).top);
	CHECK(area(View.TabHwnd()).top > nTabTop);
	CHECK(area(View.DiffHwnd()).bottom <= Client.bottom);

	// 본문은 마크업으로 해석하지 않는다. 미리보기의 CRLF 는 한 줄, 차이의 CRLF 는 두 줄이다.
	app::S_SAVE_CONFLICT Conflict = original_conflict();
	Conflict.sBaseText = "<b>a</b>&amp;\r\nb\tc";
	Conflict.sCommittedText = "x";
	Conflict.sDraftText = "a\r\n";
	View.ShowSaveConflict(Conflict);
	CHECK(contains(rich_text(View.PreviewHwnd()), L"<b>a</b>&amp;\rb\tc\r"));
	CHECK(rich_text(View.DiffHwnd()) == L"- x+ a\r\r");

	CHECK(View.Palette() == SystemHistoryPalette());
	const S_HISTORY_PALETTE Dark = DarkHistoryPalette();
	CHECK(Dark.nWindow == RGB(0x1e, 0x1e, 0x1e));
	CHECK(Dark.nBase == RGB(0x2d, 0x2d, 0x2d));
	CHECK(LightHistoryPalette().nWindow == RGB(0xf3, 0xf3, 0xf3));
	CHECK(LightHistoryPalette().nBase == RGB(0xff, 0xff, 0xff));
	View.SetPalette(Dark);
	for (const HWND hList : { View.EventListHwnd(), View.RevisionListHwnd() })
	{
		CHECK(ListView_GetBkColor(hList) == Dark.nBase);
		CHECK(ListView_GetTextColor(hList) == Dark.nText);
	}
	for (const HWND hRich : { View.PreviewHwnd(), View.DiffHwnd() })
	{
		CHECK(static_cast<COLORREF>(::SendMessageW(hRich, EM_SETBKGNDCOLOR, 0, Dark.nBase)) == Dark.nBase);
	}
	CHECK(format_at(View.PreviewHwnd(), L"<b>").crTextColor == Dark.nText);
	CHECK(std::wstring(format_at(View.DiffHwnd(), L"- x").szFaceName) == L"Tahoma");
	NONCLIENTMETRICSW Metrics{};
	Metrics.cbSize = sizeof(Metrics);
	REQUIRE(::SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(Metrics), &Metrics, 0,
		::GetDpiForWindow(View.Hwnd())));
	CHECK(std::wstring(format_at(View.PreviewHwnd(), L"<b>").szFaceName) == Metrics.lfMessageFont.lfFaceName);
	const auto colors = [&](HWND _hControl) {
		const HDC hDc = ::GetDC(_hControl);
		::SendMessageW(View.Hwnd(), WM_CTLCOLORSTATIC, reinterpret_cast<WPARAM>(hDc),
			reinterpret_cast<LPARAM>(_hControl));
		const std::pair<COLORREF, COLORREF> Result{ ::GetTextColor(hDc), ::GetBkColor(hDc) };
		::ReleaseDC(_hControl, hDc);
		return(Result);
	};
	CHECK(colors(View.RoleLabelHwnd()) == std::pair(Dark.nWindowText, Dark.nWindow));
	CHECK(colors(View.PreviewPlaceholderHwnd()) == std::pair(Dark.nPlaceholder, Dark.nBase));
	// 고정 팔레트는 테마 통지에도 남고, 강조색은 팔레트와 무관하다.
	View.OnThemeChanged();
	CHECK(View.Palette() == Dark);
	Conflict.sCommittedText = "a\n";
	Conflict.sDraftText = "";
	View.ShowSaveConflict(Conflict);
	const CHARFORMAT2W Delete = format_at(View.DiffHwnd(), L"- a");
	CHECK(Delete.crBackColor == RGB(0xff, 0xd7, 0xd5));
	CHECK(Delete.crTextColor == RGB(0x8b, 0x00, 0x00));
}

TEST_CASE("history view preview shows an RTF looking revision body verbatim",
	"[W7-history][history-view][WTL-CAP-RE-016]")
{
	C_FIXTURE Fixture;
	Fixture.Save(u8s(u8"{\\rtf1\\ansi {\\b bold} text\\par next}"));
	Fixture.Save(u8s(u8"다른 본문"));
	C_HISTORY_VIEW& View = Fixture.View();
	REQUIRE(View.SetCard(CARD_ID));

	select_rows(View.RevisionListHwnd(), { 1 }, 1);

	CHECK(rich_text(View.PreviewHwnd()) == L"{\\rtf1\\ansi {\\b bold} text\\par next}");
	CHECK_FALSE(shown(View.PreviewPlaceholderHwnd()));
}

TEST_CASE("history view diff drops only the newline the original pre block drops",
	"[W7-history][history-view][WTL-CAP-FI-104]")
{
	C_FIXTURE Fixture;
	C_HISTORY_VIEW& View = Fixture.View();
	const auto diff_of = [&](const char* _pszCommitted, const char* _pszDraft) {
		app::S_SAVE_CONFLICT Conflict = original_conflict();
		Conflict.sCommittedText = _pszCommitted;
		Conflict.sDraftText = _pszDraft;
		View.ShowSaveConflict(Conflict);
		return(rich_text(View.DiffHwnd()));
	};

	// 기대값은 원본 _diff_html 을 QTextBrowser 에 넣어 얻은 글자다.
	CHECK(diff_of("a\nsame\n", "b\nsame\n") == L"- a\r+ b\r  same");
	CHECK(diff_of("a\nsame", "b\nsame") == L"- a\r+ b\r  same");
	CHECK(diff_of("same\na\n", "same\nb\n") == L"  same\r- a\r+ b");
	CHECK(diff_of("same\na", "same\nb") == L"  same\r- a+ b");
}

TEST_CASE("thread modal guard disables only the other enabled visible windows of the thread",
	"[W7-history][history-view][modal-guard]")
{
	using pynote::harness::TestWindowOptions;
	TestWindow Owner(TestWindowOptions{ L"owner", 200, 150, true });
	TestWindow Other(TestWindowOptions{ L"other", 200, 150, true });
	TestWindow Disabled(TestWindowOptions{ L"disabled", 200, 150, true });
	TestWindow Hidden(TestWindowOptions{ L"hidden", 200, 150, false });
	auto pClosing = std::make_unique<TestWindow>(TestWindowOptions{ L"closing", 200, 150, true });
	::EnableWindow(Disabled.hwnd(), FALSE);
	const HWND hChild = ::CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10,
		Owner.hwnd(), nullptr, ::GetModuleHandleW(nullptr), nullptr);
	REQUIRE(hChild != nullptr);
	{
		// 자식 창을 넘겨도 그 최상위 창은 건드리지 않는다.
		const C_THREAD_MODAL_GUARD Guard(hChild);
		CHECK(enabled(Owner.hwnd()));
		CHECK_FALSE(enabled(Other.hwnd()));
		CHECK_FALSE(enabled(pClosing->hwnd()));
		CHECK(enabled(Hidden.hwnd()));
		{
			const C_THREAD_MODAL_GUARD Nested(Other.hwnd());
			CHECK_FALSE(enabled(Owner.hwnd()));
		}
		CHECK(enabled(Owner.hwnd()));
		CHECK_FALSE(enabled(Other.hwnd()));
		// 막은 창이 그 사이에 사라져도 된다.
		pClosing.reset();
	}
	CHECK(enabled(Owner.hwnd()));
	CHECK(enabled(Other.hwnd()));
	CHECK_FALSE(enabled(Disabled.hwnd()));
	CHECK(enabled(Hidden.hwnd()));
}

TEST_CASE("history view boxes block the other windows and keep Esc on their own box",
	"[W7-history][history-view][WTL-CAP-FI-106]")
{
	C_FIXTURE Fixture;
	TestWindow Other(pynote::harness::TestWindowOptions{ L"other", 200, 150, true });
	{
		const C_BOX_DRIVER Driver(S_BOX_PROBE::E_ACTION::Command, IDYES);
		g_Box.hOther = Other.hwnd();
		CHECK(MakeHistoryRestoreConfirm()(Fixture.Parent().hwnd(), L"과거 리비전 복구", L"질문 본문"));
		CHECK(g_Box.bSeen);
		CHECK_FALSE(g_Box.bOtherEnabled);
	}
	CHECK(enabled(Other.hwnd()));
	CHECK(enabled(Fixture.Parent().hwnd()));
	drain_messages();
	// 다른 창의 Esc 는 상자의 답이 되지 않고 그 창에 그대로 간다.
	CHECK(std::any_of(Other.messages().begin(), Other.messages().end(),
		[](const pynote::harness::RecordedMessage& _Message) {
			return(_Message.message == WM_KEYDOWN && _Message.wparam == VK_ESCAPE);
		}));
	CHECK_FALSE(Other.received(WM_COMMAND));
	{
		const C_BOX_DRIVER Driver(S_BOX_PROBE::E_ACTION::Command, IDOK);
		g_Box.hOther = Other.hwnd();
		MakeHistoryFailureNotice()(Fixture.Parent().hwnd(), L"복구 실패", L"사유");
		CHECK(g_Box.bSeen);
		CHECK_FALSE(g_Box.bOtherEnabled);
	}
	CHECK(enabled(Other.hwnd()));
}

TEST_CASE("history view does not announce a restore when the reload fails",
	"[W7-history][history-view][WTL-CAP-FI-106]")
{
	S_RELOAD_BLOCK Block;
	C_FIXTURE Fixture;
	Fixture.Save(u8s(u8"첫 줄\n새 문장"));
	C_HISTORY_VIEW& View = Fixture.View();
	int nRestored = 0;
	std::vector<std::wstring> Failures;
	std::vector<std::wstring> Notices;
	View.SetRestoreConfirm([](HWND, const std::wstring&, const std::wstring&) { return(true); });
	View.SetFailureNotice([&](HWND, const std::wstring& _sTitle, const std::wstring&) { Notices.push_back(_sTitle); });
	View.SetRestoreFailed([&](const std::wstring& _sText) { Failures.push_back(_sText); });
	View.SetCardRestored([&](const domain::S_CARD&) { ++nRestored; });
	REQUIRE(View.SetDocument(DOCUMENT_ID));
	REQUIRE(View.SetCard(CARD_ID));
	select_rows(View.RevisionListHwnd(), { 1 }, 1);
	const std::size_t nRevisions = Fixture.Revisions().size();

	sqlite3* pHandle = Fixture.Database().Handle();
	::sqlite3_commit_hook(pHandle, &mark_committed, &Block);
	::sqlite3_set_authorizer(pHandle, &deny_events_after_commit, &Block);
	View.ConfirmAndRestore();
	::sqlite3_set_authorizer(pHandle, nullptr, nullptr);
	::sqlite3_commit_hook(pHandle, nullptr, nullptr);

	CHECK(Block.nDenied > 0);
	// 커밋은 남고, 복구 알림 대신 실패 알림이 한 번 나온다.
	CHECK(Fixture.Revisions().size() == nRevisions + 1);
	CHECK(nRestored == 0);
	CHECK(Failures.size() == 1);
	CHECK(Notices == std::vector<std::wstring>{ L"복구 실패" });
}

TEST_CASE("history view conflict for an unknown card changes nothing", "[W7-history][history-view]")
{
	C_FIXTURE Fixture;
	Fixture.Save(u8s(u8"첫 줄\n새 문장"));
	C_HISTORY_VIEW& View = Fixture.View();
	REQUIRE(View.SetCard(CARD_ID));
	const std::wstring sPreview = rich_text(View.PreviewHwnd());

	app::S_SAVE_CONFLICT Conflict = original_conflict();
	Conflict.sCardId = "card-missing";
	View.ShowSaveConflict(Conflict);

	CHECK_FALSE(shown(View.NoticeHwnd()));
	CHECK(View.ActiveTab() == C_HISTORY_VIEW::TAB_EVENTS);
	CHECK(rich_text(View.PreviewHwnd()) == sPreview);
	CHECK(rich_text(View.DiffHwnd()).empty());
}

TEST_CASE("history view copy retries while another window holds the clipboard",
	"[W7-history][history-view]")
{
	C_FIXTURE Fixture;
	Fixture.Save(u8s(u8"첫 줄\n새 문장"));
	C_HISTORY_VIEW& View = Fixture.View();
	REQUIRE(View.SetCard(CARD_ID));
	select_rows(View.RevisionListHwnd(), { 1 }, 1);
	::SetFocus(View.RevisionListHwnd());
	const std::wstring sSaved = clipboard_text(Fixture.Parent().hwnd());

	std::atomic<int> nHeld{ 0 };
	std::thread Holder([&nHeld] {
		const HWND hHolder = ::CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
			nullptr, nullptr);
		const bool bOpen = open_clipboard(hHolder);
		nHeld = bOpen ? 1 : -1;
		if (bOpen)
		{
			::Sleep(60);
			::CloseClipboard();
		}
		::DestroyWindow(hHolder);
	});
	wait_until([&] { return(nHeld != 0); }, 2000ms);
	const bool bHandled = press(View, 'C', true);
	Holder.join();

	REQUIRE(nHeld == 1);
	REQUIRE(bHandled);
	CHECK(clipboard_text(Fixture.Parent().hwnd()) == row_text(View.RevisionListHwnd(), 1));
	restore_clipboard(Fixture.Parent().hwnd(), sSaved);
}

TEST_CASE("history view resize keeps the column width without measuring rows",
	"[W7-history][history-view]")
{
	C_FIXTURE Fixture;
	Fixture.Save(u8s(u8"첫 줄\n새 문장"));
	C_HISTORY_VIEW& View = Fixture.View();
	int nMeasures = 0;
	for (const HWND hList : { View.EventListHwnd(), View.RevisionListHwnd() })
	{
		REQUIRE(::SetWindowSubclass(hList, &count_measures, 77, reinterpret_cast<DWORD_PTR>(&nMeasures)));
	}
	REQUIRE(View.SetDocument(DOCUMENT_ID));
	REQUIRE(View.SetCard(CARD_ID));
	CHECK(nMeasures > 0);

	nMeasures = 0;
	::MoveWindow(View.Hwnd(), 0, 0, 160, 500, FALSE);
	::MoveWindow(View.Hwnd(), 0, 0, 150, 600, FALSE);
	CHECK(nMeasures == 0);

	// 좁은 창에서는 열 너비가 가장 긴 행 + 여백이다.
	const HWND hList = View.EventListHwnd();
	const int nWidth = ListView_GetColumnWidth(hList, 0);
	int nWidest = 0;
	for (int i = 0; i < ListView_GetItemCount(hList); ++i)
	{
		const std::wstring sRow = row_text(hList, i);
		nWidest = (std::max)(nWidest, static_cast<int>(ListView_GetStringWidth(hList, sRow.c_str())));
	}
	CHECK(nWidth == nWidest + ::MulDiv(16, static_cast<int>(::GetDpiForWindow(View.Hwnd())), 96));

	// 글꼴이 다시 만들어지면 다시 잰다.
	nMeasures = 0;
	::SendMessageW(View.Hwnd(), WM_DPICHANGED_AFTERPARENT, 0, 0);
	CHECK(nMeasures > 0);
}

TEST_CASE("history view keeps the reading position and selection across a recolor",
	"[W7-history][history-view]")
{
	C_FIXTURE Fixture;
	std::string sLong;
	for (int i = 0; i < 6000; ++i) { sLong += "line " + std::to_string(i) + "\n"; }
	Fixture.Save(sLong);
	Fixture.Save(sLong + "tail\n");
	C_HISTORY_VIEW& View = Fixture.View();
	REQUIRE(View.SetCard(CARD_ID));
	select_rows(View.RevisionListHwnd(), { 0, 1 }, 1);
	const HWND hPreview = View.PreviewHwnd();
	const HWND hDiff = View.DiffHwnd();
	for (const HWND hRich : { hPreview, hDiff })
	{
		CHARRANGE Range{ 100, 130 };
		::SendMessageW(hRich, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&Range));
		// 픽셀 위치가 16비트를 넘는 깊이까지 내려간다.
		::SendMessageW(hRich, EM_LINESCROLL, 0,
			5000 - ::SendMessageW(hRich, EM_GETFIRSTVISIBLELINE, 0, 0));
	}
	const S_RICH_POSITION Preview = rich_position(hPreview);
	const S_RICH_POSITION Diff = rich_position(hDiff);
	REQUIRE(Preview == S_RICH_POSITION{ 5000, 100, 130 });
	REQUIRE(Diff == S_RICH_POSITION{ 5000, 100, 130 });

	View.SetPalette(DarkHistoryPalette());
	CHECK(rich_position(hPreview) == Preview);
	CHECK(rich_position(hDiff) == Diff);
	::SendMessageW(View.Hwnd(), WM_THEMECHANGED, 0, 0);
	CHECK(rich_position(hPreview) == Preview);
	CHECK(rich_position(hDiff) == Diff);
	::SendMessageW(View.Hwnd(), WM_DPICHANGED_AFTERPARENT, 0, 0);
	CHECK(rich_position(hPreview) == Preview);
	CHECK(rich_position(hDiff) == Diff);

	// 다른 리비전을 고르면 맨 위에서 시작한다.
	select_rows(View.RevisionListHwnd(), { 0 }, 0);
	CHECK(rich_position(hPreview).nFirstLine == 0);
}
