// 설정 창의 숫자 한계, 카드 휴지통 미리보기 자르기, 응용의 실제 ID 생성기를 창이 있는 상태에서 본다.
// 실제 CApplication 을 임시 DB 위에 띄우며 실입력은 없다(메시지를 시험 창에 직접 보낸다).
#include <catch_amalgamated.hpp>

#include "CCardList.h"
#include "CCardTrashDialog.h"
#include "CSettingsDialog.h"
#include "pynote/harness/app_fixture.h"

#include "Resource.h"
#include "pynote/core/application/card_service.h"
#include "pynote/core/application/purge_service.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"

#include <set>
#include <string>
#include <vector>

namespace
{
	namespace application = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::literals::operator""_s;
	using E_CONTROL = pynote::shell::E_SETTINGS_CONTROL;

	std::wstring window_text(HWND _hWnd)
	{
		wchar_t Text[64]{};
		::GetWindowTextW(_hWnd, Text, ARRAYSIZE(Text));
		return(Text);
	}

	// 칸 전체를 고른 뒤 한 글자씩 친다.
	void type(C_SETTINGS_DIALOG& _Dialog, E_CONTROL _eControl, const wchar_t* _pszText)
	{
		const HWND hEdit = _Dialog.Control(_eControl);
		::SendMessageW(hEdit, EM_SETSEL, 0, -1);
		for (const wchar_t* pch = _pszText; *pch; ++pch) { ::SendMessageW(hEdit, WM_CHAR, *pch, 1); }
	}

	// 초점이 떠날 때의 확정이다.
	void commit(C_SETTINGS_DIALOG& _Dialog, E_CONTROL _eControl)
	{
		::SendMessageW(_Dialog.Hwnd(), WM_COMMAND, MAKEWPARAM(0, EN_KILLFOCUS),
			reinterpret_cast<LPARAM>(_Dialog.Control(_eControl)));
	}

	// 메뉴의 설정 명령으로 응용의 실제 설정 창을 열고 _Script 를 돌린다.
	void run_settings(C_APP_FIXTURE& _App, const std::function<void(C_SETTINGS_DIALOG&)>& _Script)
	{
		bool bRan = false;
		_App.OnRunSettings = [&](C_SETTINGS_DIALOG& _Dialog, HINSTANCE _hInstance, HWND _hOwner)
		{
			if (!_Dialog.Open(_hInstance, _hOwner)) { return; }
			bRan = true;
			_Script(_Dialog);
			_Dialog.Cancel();
		};
		::SendMessageW(_App.Window(0).m_hWnd, WM_COMMAND, MAKEWPARAM(IDM_SETTINGS, 0), 0);
		_App.OnRunSettings = nullptr;
		REQUIRE(bRan);
	}

	struct S_TYPED
	{
		E_CONTROL eControl;
		const wchar_t* pszBase;
		const wchar_t* pszInput;
		const wchar_t* pszTyped;
		const wchar_t* pszCommitted;
	};
}

// 대응 원본: 없음. ui/settings_dialog.py 의 setRange(0.1, 60.0), setRange(1, 100), setRange(0.25, 24 * 365) 를
// 한계까지 치는 원본 시험이 없어 pytest node ID 는 존재하지 않는다. 기대 글은 원본 설정 창에 같은 글자를
// 쳐서 잰 값이다.
TEST_CASE("WTL-CAP-FI-112 the settings fields accept their limits and refuse one step outside", "[finish3-store-ui][WTL-CAP-FI-112][WTL-CAP-FI-113][WTL-CAP-FI-116]")
{
	C_APP_FIXTURE App;
	const std::string sDocumentId = App.CreateDocument(u8"설정 문서"_s, 1);
	App.Start();

	const S_TYPED Cases[] = {
		{ E_CONTROL::DraftIdleSeconds, L"5", L"0.1", L"0.1", L"0.10" },
		{ E_CONTROL::DraftIdleSeconds, L"5", L"0.09", L"0.09", L"5.00" },
		{ E_CONTROL::DraftIdleSeconds, L"5", L"60", L"60", L"60.00" },
		{ E_CONTROL::DraftIdleSeconds, L"5", L"61", L"6", L"6.00" },
		{ E_CONTROL::DraftIdleSeconds, L"5", L"60.01", L"60.0", L"60.00" },
		{ E_CONTROL::PreviewLines, L"5", L"1", L"1", L"1" },
		{ E_CONTROL::PreviewLines, L"5", L"0", L"0", L"5" },
		{ E_CONTROL::PreviewLines, L"5", L"100", L"100", L"100" },
		{ E_CONTROL::PreviewLines, L"5", L"101", L"10", L"10" },
		{ E_CONTROL::BackupInterval, L"5", L"0.25", L"0.25", L"0.25" },
		{ E_CONTROL::BackupInterval, L"5", L"0.24", L"0.24", L"5.00" },
		{ E_CONTROL::BackupInterval, L"5", L"8760", L"8760", L"8760.00" },
		{ E_CONTROL::BackupInterval, L"5", L"8761", L"876", L"876.00" },
		{ E_CONTROL::BackupInterval, L"5", L"8760.01", L"8760.0", L"8760.00" },
	};
	std::vector<std::pair<std::wstring, std::wstring>> Seen;
	run_settings(App, [&](C_SETTINGS_DIALOG& _Dialog)
		{
			for (const S_TYPED& Case : Cases)
			{
				type(_Dialog, Case.eControl, Case.pszBase);
				commit(_Dialog, Case.eControl);
				type(_Dialog, Case.eControl, Case.pszInput);
				const std::wstring sTyped = window_text(_Dialog.Control(Case.eControl));
				commit(_Dialog, Case.eControl);
				Seen.emplace_back(sTyped, window_text(_Dialog.Control(Case.eControl)));
			}
		});
	REQUIRE(Seen.size() == std::size(Cases));
	for (std::size_t i = 0; i < std::size(Cases); ++i)
	{
		INFO("case " << i);
		CHECK(Seen[i].first == Cases[i].pszTyped);
		CHECK(Seen[i].second == Cases[i].pszCommitted);
	}

	// 저장된 값이 범위 밖이면 열 때 한계로 잘리고, 그대로 저장하면 한계값이 남는다.
	struct S_STORED
	{
		const char* pszSet;
		const wchar_t* pszIdle;
		const wchar_t* pszPreview;
		const wchar_t* pszInterval;
		std::int64_t nIdleMs;
		std::int64_t nPreview;
		double dInterval;
	};
	const S_STORED Stored[] = {
		{ "draft_idle_ms = 1, preview_lines = 1000, backup_interval_hours = 0.1",
			L"0.10", L"100", L"0.25", 100, 100, 0.25 },
		{ "draft_idle_ms = 100000, preview_lines = 1, backup_interval_hours = 10000",
			L"60.00", L"1", L"8760.00", 60000, 1, 8760.0 },
	};
	for (const S_STORED& Case : Stored)
	{
		INFO(Case.pszSet);
		App.Execute(std::string("UPDATE data_policy_settings SET ") + Case.pszSet + " WHERE id = 1");
		std::wstring sIdle;
		std::wstring sPreview;
		std::wstring sInterval;
		bool bApplied = false;
		run_settings(App, [&](C_SETTINGS_DIALOG& _Dialog)
			{
				sIdle = window_text(_Dialog.Control(E_CONTROL::DraftIdleSeconds));
				sPreview = window_text(_Dialog.Control(E_CONTROL::PreviewLines));
				sInterval = window_text(_Dialog.Control(E_CONTROL::BackupInterval));
				bApplied = _Dialog.Apply();
			});
		CHECK(sIdle == Case.pszIdle);
		CHECK(sPreview == Case.pszPreview);
		CHECK(sInterval == Case.pszInterval);
		REQUIRE(bApplied);
		const auto Policy = pynote::shell::LoadDataPolicy(App.App().Database());
		REQUIRE(Policy.has_value());
		CHECK(Policy->nDraftIdleMs == Case.nIdleMs);
		CHECK(Policy->nPreviewLines == Case.nPreview);
		CHECK(Policy->dBackupIntervalHours == Case.dInterval);
	}
}

// 대응 원본: 없음. ui/document_page.py 의 open_card_trash 는 body[:120] 을 보이지만 그 길이를 보는 원본
// 시험이 없어 pytest node ID 는 존재하지 않는다.
TEST_CASE("WTL-CAP-FI-073 the card trash preview stops after 120 code points", "[finish3-store-ui][WTL-CAP-FI-073]")
{
	C_APP_FIXTURE App;
	const std::string sDocumentId = App.CreateDocument(u8"휴지통 문서"_s, 1);
	// 100번째 뒤의 글자는 UTF-16 두 단위라 단위 수로 자르면 길이가 어긋난다.
	std::string sLong = std::string(100, 'a') + u8"\U0001F600"_s;
	for (int i = 0; i < 30; ++i) { sLong += u8"가"_s; }
	const std::string sExact = std::string(119, 'b') + u8"끝"_s;
	const std::string sFirst = App.CreateCard(sDocumentId, sLong);
	const std::string sSecond = App.CreateCard(sDocumentId, sExact);
	App.Start();
	C_DOCUMENT_PAGE& Page = App.Window(0).DocumentPage();
	REQUIRE(Page.DeleteCards({ sFirst, sSecond }));

	std::vector<std::wstring> Items;
	App.OnRunCardTrash = [&](C_CARD_TRASH_DIALOG& _Dialog, HINSTANCE _hInstance, HWND _hOwner)
	{
		if (!_Dialog.Open(_hInstance, _hOwner)) { return; }
		const auto nCount = ::SendMessageW(_Dialog.ListHwnd(), LB_GETCOUNT, 0, 0);
		for (LRESULT i = 0; i < nCount; ++i)
		{
			const auto nLength = ::SendMessageW(_Dialog.ListHwnd(), LB_GETTEXTLEN, static_cast<WPARAM>(i), 0);
			std::wstring sItem(static_cast<std::size_t>(nLength) + 1, L'\0');
			::SendMessageW(_Dialog.ListHwnd(), LB_GETTEXT, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(sItem.data()));
			sItem.resize(static_cast<std::size_t>(nLength));
			Items.push_back(sItem);
		}
		_Dialog.Close();
	};
	const HWND hButton = Page.TrashButtonHwnd();
	::SendMessageW(::GetParent(hButton), WM_COMMAND,
		MAKEWPARAM(::GetDlgCtrlID(hButton), BN_CLICKED), reinterpret_cast<LPARAM>(hButton));

	const std::wstring sShownLong = std::wstring(100, L'a') + L"\U0001F600" + std::wstring(19, L'가');
	const std::wstring sShownExact = std::wstring(119, L'b') + L"끝";
	REQUIRE(Items.size() == 2);
	CHECK(Items[0] == L"기록 #" + std::to_wstring(App.Card(sFirst).nCaptureSeq) + L" · " + sShownLong);
	CHECK(Items[1] == L"기록 #" + std::to_wstring(App.Card(sSecond).nCaptureSeq) + L" · " + sShownExact);
}

// 대응 원본: tests/integration/test_purge_service.py::test_card_purge_redacts_shared_operation_and_never_reuses_sequences
// (원본은 순번을 본다. 원본 ID 는 uuid4 라 재사용 시험이 없어, 여기서는 응용의 실제 생성기로 만든 ID 를 본다.)
TEST_CASE("WTL-CAP-NC-039 ids from the application generator are not reused after a purge", "[finish3-store-ui][WTL-CAP-NC-039]")
{
	C_APP_FIXTURE App;
	const std::string sDocumentId = App.CreateDocument(u8"식별자 문서"_s, 1);
	App.Start();

	std::set<std::string> Seen;
	const auto take = [&Seen](const std::string& _sId) {
		INFO(_sId);
		// 원본 str(uuid.uuid4()) 와 같은 모양(버전 4)이어야 한다.
		REQUIRE(_sId.size() == 36);
		CHECK(_sId[14] == '4');
		CHECK(Seen.insert(_sId).second);
	};
	// 응용이 돌고 있으면 픽스처의 카드 생성은 응용의 카드 서비스(실제 ID 생성기)를 지난다.
	const auto create_card = [&App, &take](const std::string& _sDocumentId) {
		const std::string sCardId = App.CreateCard(_sDocumentId, u8"본문"_s);
		take(sCardId);
		take(App.Card(sCardId).sCurrentRevisionId.value_or(std::string{}));
		return(sCardId);
	};
	const auto create_document = [&App, &take]() {
		REQUIRE(App.App().CreateDocumentInNewWindow());
		C_MAIN& Window = App.Window(App.WindowCount() - 1);
		const auto sId = Window.DocumentPage().DocumentId();
		take(sId);
		::SendMessageW(Window.m_hWnd, WM_CLOSE, 0, 0);
		C_APP_FIXTURE::Pump();
		return(sId);
	};

	const std::string sCardId = create_card(sDocumentId);
	const std::string sGoneDocumentId = create_document();
	App.Execute(u8"UPDATE cards SET deleted_at_us = 5 WHERE id = '"_s + sCardId + "'");
	App.Execute(u8"UPDATE documents SET trashed_at_us = 5 WHERE id = '"_s + sGoneDocumentId + "'");
	application::C_PURGE_SERVICE Purge(App.App().Database(), App.App().Repositories(),
		[] { return(std::int64_t{ 4'000'000'000'000'000 }); });
	application::S_PURGE_RESULT Result;
	REQUIRE(Purge.PurgeCard(sCardId, 30, &Result) == application::E_PURGE_RESULT::Ok);
	App.PurgeDocument(sGoneDocumentId);
	create_card(sDocumentId);
	create_document();

	// 응용을 다시 띄워도 지운 ID 가 다시 나오지 않아야 한다.
	App.Stop();
	App.Start();
	create_card(sDocumentId);
	create_document();
}
