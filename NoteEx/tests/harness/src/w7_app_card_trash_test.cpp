// W7 [card-trash] - 카드 휴지통 대화상자(복구·완전 삭제)와 카드 열기·이동·삭제 실패 알림을 실제
// CApplication + C_MAIN 위에서 본다. 원본은 ui/document_page.py 의 open_card_trash·_restore_trash_item·
// _purge_trash_item 과 _open_card·_move_card·_delete_cards 다. 상자는 픽스처 대역이고 실입력은 없다.
#include <catch_amalgamated.hpp>

#include "CCardList.h"
#include "CCardTrashDialog.h"
#include "pynote/harness/app_fixture.h"

#include "Resource.h"
#include "pynote/core/domain/card_list_projection.h"
#include "pynote/core/storage/repositories.h"

#include <functional>
#include <string>
#include <vector>

namespace
{
	namespace storage = pynote::core::storage;
	namespace domain = pynote::core::domain;
	using pynote::harness::C_APP_FIXTURE;
	using pynote::harness::literals::operator""_s;

	// 문서 하나에 카드 셋을 심고 창 하나로 뜬 상태다.
	class C_TRASH_SCENE
	{
	public:
		C_TRASH_SCENE()
		{
			sDocumentId = App.CreateDocument(u8"휴지통 문서"_s, 1);
			sFirst = App.CreateCard(sDocumentId, u8"첫 카드"_s);
			sSecond = App.CreateCard(sDocumentId, u8"둘째\n카드"_s);
			sThird = App.CreateCard(sDocumentId, u8"셋째 카드"_s);
			App.Start();
		}

		C_DOCUMENT_PAGE& Page() { return(App.Window(0).DocumentPage()); }

		void Delete(const std::vector<std::string>& _Ids) { REQUIRE(Page().DeleteCards(_Ids)); }
		// 보존 기간(30 일)을 한참 넘긴 삭제로 만든다.
		void Age(const std::string& _sCardId)
		{
			App.Execute(u8"UPDATE cards SET deleted_at_us = 5 WHERE id = '"_s + _sCardId + "'");
		}

		// 셋째 카드를 열어 고친다. 이탈 질문은 저장이 실패할 때만 뜨므로(원본 can_leave_editor) 저장을 막는다.
		void Dirty()
		{
			REQUIRE(Page().OpenCard(sThird));
			C_APP_FIXTURE::Type(App.Window(0), L"더티");
			REQUIRE(Page().HasDirtySession());
			App.Execute("CREATE TRIGGER deny_save BEFORE UPDATE OF body ON cards "
				"BEGIN SELECT RAISE(ABORT, 'deny'); END");
		}

		bool Exists(const std::string& _sCardId)
		{
			domain::S_CARD Card;
			return(App.App().Repositories().GetCard(_sCardId, &Card) == storage::E_REPO_RESULT::Ok);
		}
		bool Deleted(const std::string& _sCardId) { return(App.Card(_sCardId).nDeletedAtUs.has_value()); }
		bool Listed(const std::string& _sCardId)
		{
			return(Page().CardList().Projection()->RowForCard(_sCardId).has_value());
		}

		// 휴지통 단추를 누르고 실행기가 받은 대화상자를 열어 _Script 를 돌린다.
		void Trash(const std::function<void(C_CARD_TRASH_DIALOG&)>& _Script)
		{
			int nRuns = 0;
			App.OnRunCardTrash = [&](C_CARD_TRASH_DIALOG& _Dialog, HINSTANCE _hInstance, HWND _hOwner)
			{
				++nRuns;
				CHECK(_hOwner == App.Window(0).m_hWnd);
				REQUIRE(_Dialog.Open(_hInstance, _hOwner));
				_Script(_Dialog);
				_Dialog.Close();
			};
			const HWND hButton = Page().TrashButtonHwnd();
			::SendMessageW(::GetParent(hButton), WM_COMMAND,
				MAKEWPARAM(::GetDlgCtrlID(hButton), BN_CLICKED), reinterpret_cast<LPARAM>(hButton));
			REQUIRE(nRuns == 1);
		}

		C_APP_FIXTURE App;
		std::string sDocumentId;
		std::string sFirst;
		std::string sSecond;
		std::string sThird;
	};

	void press(HWND _hDialog, int _nId)
	{
		::SendMessageW(_hDialog, WM_COMMAND, MAKEWPARAM(_nId, BN_CLICKED),
			reinterpret_cast<LPARAM>(::GetDlgItem(_hDialog, _nId)));
	}

	void select(C_CARD_TRASH_DIALOG& _Dialog, int _nIndex)
	{
		::SendMessageW(_Dialog.ListHwnd(), LB_SETCURSEL, static_cast<WPARAM>(_nIndex), 0);
	}

	std::wstring text_of(HWND _hWnd)
	{
		wchar_t Text[128]{};
		::GetWindowTextW(_hWnd, Text, ARRAYSIZE(Text));
		return(Text);
	}

	std::wstring item_of(C_CARD_TRASH_DIALOG& _Dialog, int _nIndex)
	{
		wchar_t Text[256]{};
		::SendMessageW(_Dialog.ListHwnd(), LB_GETTEXT, static_cast<WPARAM>(_nIndex), reinterpret_cast<LPARAM>(Text));
		return(Text);
	}

	std::wstring wide_id(const std::string& _sId) { return(std::wstring(_sId.begin(), _sId.end())); }
}

TEST_CASE("the card trash lists the deleted cards and restore returns the chosen one", "[w7-app-card-trash][WTL-CAP-FI-073][WTL-CAP-FI-074]")
{
	C_TRASH_SCENE Scene;
	Scene.Delete({ Scene.sFirst, Scene.sSecond });
	REQUIRE_FALSE(Scene.Listed(Scene.sSecond));
	const auto nFirstSeq = Scene.App.Card(Scene.sFirst).nCaptureSeq;
	const auto nSecondSeq = Scene.App.Card(Scene.sSecond).nCaptureSeq;

	Scene.Trash([&](C_CARD_TRASH_DIALOG& _Dialog)
		{
			const HWND hDialog = _Dialog.Hwnd();
			CHECK(text_of(hDialog) == L"카드 휴지통");
			CHECK(text_of(::GetDlgItem(hDialog, C_CARD_TRASH_DIALOG::IDC_RESTORE)) == L"복구");
			CHECK(text_of(::GetDlgItem(hDialog, C_CARD_TRASH_DIALOG::IDC_PURGE)) == L"완전 삭제…");
			CHECK(text_of(::GetDlgItem(hDialog, IDCANCEL)) == L"닫기");
			REQUIRE(::SendMessageW(_Dialog.ListHwnd(), LB_GETCOUNT, 0, 0) == 2);
			CHECK(item_of(_Dialog, 0) == L"기록 #" + std::to_wstring(nFirstSeq) + L" · 첫 카드");
			CHECK(item_of(_Dialog, 1) == L"기록 #" + std::to_wstring(nSecondSeq) + L" · 둘째 카드");
			select(_Dialog, 1);
			press(hDialog, C_CARD_TRASH_DIALOG::IDC_RESTORE);
			CHECK(_Dialog.Hwnd() == nullptr);
		});

	CHECK_FALSE(Scene.Deleted(Scene.sSecond));
	CHECK(Scene.Listed(Scene.sSecond));
	CHECK(Scene.Deleted(Scene.sFirst));
	CHECK(Scene.App.Messages.empty());
}

TEST_CASE("with no trash item chosen the modal trash dialog does nothing and closes", "[w7-app-card-trash]")
{
	C_TRASH_SCENE Scene;
	Scene.Delete({ Scene.sFirst });
	Scene.App.bDocumentConfirm = true;
	Scene.App.DocumentInput = L"PURGE";
	Scene.App.OnRunCardTrash = [](C_CARD_TRASH_DIALOG& _Dialog, HINSTANCE _hInstance, HWND _hOwner)
	{
		REQUIRE(_Dialog.Open(_hInstance, _hOwner));
		select(_Dialog, -1);
		for (const int nId : { C_CARD_TRASH_DIALOG::IDC_RESTORE, C_CARD_TRASH_DIALOG::IDC_PURGE, IDCANCEL })
		{
			::PostMessageW(_Dialog.Hwnd(), WM_COMMAND, MAKEWPARAM(nId, BN_CLICKED), 0);
		}
		_Dialog.RunModal(_hInstance, _hOwner);
		CHECK(_Dialog.Hwnd() == nullptr);
		CHECK(::IsWindowEnabled(_hOwner) != FALSE);
	};
	const HWND hButton = Scene.Page().TrashButtonHwnd();
	::SendMessageW(::GetParent(hButton), WM_COMMAND, MAKEWPARAM(::GetDlgCtrlID(hButton), BN_CLICKED),
		reinterpret_cast<LPARAM>(hButton));

	CHECK(Scene.Deleted(Scene.sFirst));
	CHECK(Scene.App.DocumentAsks.empty());
	CHECK(Scene.App.Messages.empty());
}

TEST_CASE("purging a trashed card needs both confirmations and removes only that card", "[w7-app-card-trash][WTL-CAP-FI-075]")
{
	C_TRASH_SCENE Scene;
	Scene.Delete({ Scene.sFirst, Scene.sSecond });
	Scene.Age(Scene.sFirst);
	Scene.Age(Scene.sSecond);

	Scene.Trash([&](C_CARD_TRASH_DIALOG& _Dialog)
		{
			const HWND hDialog = _Dialog.Hwnd();
			select(_Dialog, 1);
			Scene.App.DocumentInput = L"PURGE";
			press(hDialog, C_CARD_TRASH_DIALOG::IDC_PURGE);
			CHECK(Scene.App.DocumentAsks == std::vector<std::wstring>{ L"비가역 완전 삭제" });
			CHECK(Scene.Exists(Scene.sSecond));

			Scene.App.bDocumentConfirm = true;
			Scene.App.DocumentInput = L"purge";
			press(hDialog, C_CARD_TRASH_DIALOG::IDC_PURGE);
			CHECK(Scene.App.DocumentAsks.back() == L"완전 삭제 재확인");
			CHECK(Scene.Exists(Scene.sSecond));
			Scene.App.DocumentInput = std::nullopt;
			press(hDialog, C_CARD_TRASH_DIALOG::IDC_PURGE);
			CHECK(Scene.Exists(Scene.sSecond));
			REQUIRE(_Dialog.Hwnd() == hDialog);

			Scene.App.DocumentInput = L"PURGE";
			press(hDialog, C_CARD_TRASH_DIALOG::IDC_PURGE);
			CHECK(_Dialog.Hwnd() == nullptr);
		});

	CHECK_FALSE(Scene.Exists(Scene.sSecond));
	CHECK(Scene.Deleted(Scene.sFirst));
	CHECK(Scene.App.Messages.empty());
}

TEST_CASE("purging within the retention period is refused with the original message", "[w7-app-card-trash]")
{
	C_TRASH_SCENE Scene;
	Scene.Delete({ Scene.sFirst });
	Scene.App.bDocumentConfirm = true;
	Scene.App.DocumentInput = L"PURGE";

	Scene.Trash([&](C_CARD_TRASH_DIALOG& _Dialog)
		{
			const HWND hDialog = _Dialog.Hwnd();
			press(hDialog, C_CARD_TRASH_DIALOG::IDC_PURGE);
			REQUIRE(Scene.App.Messages.size() == 1);
			CHECK(Scene.App.Messages[0].sTitle == L"카드 완전 삭제 실패");
			CHECK(Scene.App.Messages[0].sText == L"휴지통 보존 기간이 지나지 않은 카드입니다.");
			CHECK(Scene.App.Messages[0].hParent == hDialog);
			CHECK(_Dialog.Hwnd() == hDialog);
		});

	CHECK(Scene.Deleted(Scene.sFirst));
}

TEST_CASE("a refused leave gate keeps the trash untouched", "[w7-app-card-trash]")
{
	C_TRASH_SCENE Scene;
	Scene.Delete({ Scene.sFirst });
	Scene.Age(Scene.sFirst);
	Scene.Dirty();
	Scene.App.bDocumentConfirm = true;
	Scene.App.DocumentInput = L"PURGE";

	Scene.Trash([&](C_CARD_TRASH_DIALOG& _Dialog)
		{
			const HWND hDialog = _Dialog.Hwnd();
			press(hDialog, C_CARD_TRASH_DIALOG::IDC_RESTORE);
			CHECK(Scene.App.nLeaveAsks == 1);
			CHECK(Scene.Deleted(Scene.sFirst));
			press(hDialog, C_CARD_TRASH_DIALOG::IDC_PURGE);
			CHECK(Scene.App.nLeaveAsks == 2);
			CHECK(Scene.Exists(Scene.sFirst));
			CHECK(_Dialog.Hwnd() == hDialog);
		});

	CHECK(Scene.Deleted(Scene.sFirst));
	CHECK(Scene.App.Messages.empty());
}

TEST_CASE("opening a card that was deleted elsewhere reports the failure without asking to leave", "[w7-app-card-trash]")
{
	C_TRASH_SCENE Scene;
	Scene.Dirty();
	Scene.App.Execute(u8"UPDATE cards SET deleted_at_us = 5 WHERE id = '"_s + Scene.sSecond + "'");
	const std::wstring sExpected = L"'활성 카드가 아닙니다: " + wide_id(Scene.sSecond) + L"'";

	// 목록 클릭의 열기다 - 열기 결과를 버리는 자리다.
	C_CARD_LIST& List = Scene.Page().CardList();
	const auto nRow = List.Projection()->RowForCard(Scene.sSecond);
	REQUIRE(nRow);
	const S_DIP_RECT Row = List.RowRectDip(*nRow);
	const int nDpi = static_cast<int>(::GetDpiForWindow(Scene.Page().CardListHwnd()));
	const LPARAM nPoint = MAKELPARAM(::MulDiv(Row.nLeft + Row.nWidth / 2, nDpi, USER_DEFAULT_SCREEN_DPI),
		::MulDiv(Row.nTop + Row.nHeight / 2, nDpi, USER_DEFAULT_SCREEN_DPI));
	::SendMessageW(Scene.Page().CardListHwnd(), WM_LBUTTONDOWN, MK_LBUTTON, nPoint);
	::SendMessageW(Scene.Page().CardListHwnd(), WM_LBUTTONUP, 0, nPoint);
	C_APP_FIXTURE::Pump();

	REQUIRE(Scene.App.Messages.size() == 1);
	CHECK(Scene.App.Messages[0].sTitle == L"카드 열기 실패");
	CHECK(Scene.App.Messages[0].sText == sExpected);

	// 검색·외부 요청의 열기도 한 번만 알린다.
	CHECK_FALSE(Scene.Page().OpenCard(Scene.sSecond));
	CHECK(Scene.App.Messages.size() == 2);
	CHECK(Scene.App.nLeaveAsks == 0);
	CHECK(Scene.Page().EditorCardId() == Scene.sThird);
}

TEST_CASE("a failed card move reports the original title", "[w7-app-card-trash]")
{
	C_TRASH_SCENE Scene;
	Scene.App.Execute("CREATE TRIGGER deny_move BEFORE UPDATE OF position_key ON cards "
		"BEGIN SELECT RAISE(ABORT, 'deny move'); END");

	CHECK_FALSE(Scene.Page().MoveCard(Scene.sThird, Scene.sFirst));

	REQUIRE(Scene.App.Messages.size() == 1);
	CHECK(Scene.App.Messages[0].sTitle == L"카드 이동 실패");
	CHECK(Scene.App.Messages[0].sText.find(L"deny move") != std::wstring::npos);
}

TEST_CASE("a failed card delete reports the original title", "[w7-app-card-trash]")
{
	C_TRASH_SCENE Scene;
	Scene.App.Execute("CREATE TRIGGER deny_delete BEFORE UPDATE OF deleted_at_us ON cards "
		"BEGIN SELECT RAISE(ABORT, 'deny delete'); END");

	CHECK_FALSE(Scene.Page().DeleteCards({ Scene.sFirst }));

	REQUIRE(Scene.App.Messages.size() == 1);
	CHECK(Scene.App.Messages[0].sTitle == L"카드 삭제 실패");
	CHECK(Scene.App.Messages[0].sText.find(L"deny delete") != std::wstring::npos);
	CHECK_FALSE(Scene.Deleted(Scene.sFirst));
}

TEST_CASE("a leave the user refused shows no failure box for open move or delete", "[w7-app-card-trash]")
{
	C_TRASH_SCENE Scene;
	Scene.Dirty();

	CHECK_FALSE(Scene.Page().OpenCard(Scene.sFirst));
	CHECK_FALSE(Scene.Page().MoveCard(Scene.sSecond, Scene.sFirst));
	CHECK_FALSE(Scene.Page().DeleteCards({ Scene.sFirst }));

	CHECK(Scene.App.nLeaveAsks == 3);
	CHECK(Scene.App.Messages.empty());
}
