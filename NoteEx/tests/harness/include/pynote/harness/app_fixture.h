#pragma once

// 앱 객체(CApplication + C_MAIN)를 임시 DB·임시 INI·임시 LOCALAPPDATA 로 띄우는 픽스처다.
//
// 격리 계약: Start 는 DB·LOCALAPPDATA 가 이 픽스처의 임시 폴더 안이고 레지스트리 뿌리가 시험
// 전용 접두사 아래일 때만 앱을 만든다. 하나라도 벗어나면 앱 객체를 만들기 전에 예외를 던진다.
// 사용자의 실제 DB·INI·레지스트리에 닿는 구성은 실행되지 않는다.
//
// CApplication.h 가 windows.h 와 core 헤더를 정해진 순서로 읽으므로(그 머리 주석) 이 헤더를
// ATL/WTL 헤더나 CMain.h 앞뒤 어느 쪽에 두어도 된다.

#include "CApplication.h"
#include "CMain.h"
#include "pynote/core/application/draft_coordinator.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pynote::harness
{
	namespace literals
	{
		// u8"한글"_s - 저장소와 같은 UTF-8 std::string 이다.
		inline std::string operator""_s(const char8_t* _pText, std::size_t _nLength)
		{
			return(std::string(reinterpret_cast<const char*>(_pText), _nLength));
		}
	}

	struct S_APP_LOCATIONS
	{
		std::filesystem::path Database;
		std::filesystem::path LocalAppData;
		std::wstring sRegistryRoot;
	};

	// 격리됐으면 빈 문자열이고 아니면 어느 항목이 왜 거부됐는지다. 파일 시스템의 후보 경로를
	// 열지 않는다 - 사전식으로 벗어난 경로는 디스크를 건드리기 전에 거부한다.
	std::string CheckAppIsolation(
		const S_APP_LOCATIONS& _Locations, const std::filesystem::path& _FixtureRoot);

	struct S_APP_MESSAGE
	{
		HWND hParent{ nullptr };
		std::wstring sTitle;
		std::wstring sText;
		UINT nIcon{ 0 };
	};

	// OutputDebugStringW 로 나간 줄(DBGPRINT)을 살아 있는 동안 모은다.
	class C_DEBUG_OUTPUT_CAPTURE final
	{
	public:
		C_DEBUG_OUTPUT_CAPTURE();
		~C_DEBUG_OUTPUT_CAPTURE();
		C_DEBUG_OUTPUT_CAPTURE(const C_DEBUG_OUTPUT_CAPTURE&) = delete;
		C_DEBUG_OUTPUT_CAPTURE& operator=(const C_DEBUG_OUTPUT_CAPTURE&) = delete;

		bool Contains(const std::wstring& _sText) const;

	private:
		void* m_pHandler{ nullptr };
	};

	class C_APP_FIXTURE final
	{
	public:
		C_APP_FIXTURE();
		~C_APP_FIXTURE();
		C_APP_FIXTURE(const C_APP_FIXTURE&) = delete;
		C_APP_FIXTURE& operator=(const C_APP_FIXTURE&) = delete;

		// 기본값은 격리된 위치다. 시험이 바꿀 수 있지만 Start 가 다시 검사한다.
		S_APP_LOCATIONS& Locations() noexcept { return(m_Locations); }
		const std::filesystem::path& Root() const noexcept { return(m_Root); }

		// 앱이 꺼져 있을 때 같은 DB 를 최신 스키마로 열어 읽거나 씨앗을 심는다.
		void WithDatabase(const std::function<void(
			core::storage::C_DATABASE&, core::storage::C_REPOSITORIES&)>& _Action);

		// 격리 위반·기동 실패면 std::runtime_error 다.
		void Start(const std::vector<std::wstring>& _Paths = {});
		CApplication::E_INITIALIZE_RESULT TryStart(const std::vector<std::wstring>& _Paths = {});
		// 앱을 내리고 큐를 비운다. 메인 창이나 디스패처가 남으면 std::runtime_error 다.
		void Stop();
		bool Running() const noexcept { return(m_App != nullptr); }
		// 제품의 메시지 루프를 WM_QUIT 까지 돌리고 종료 코드를 돌려준다. 10 초 안에 끝나지
		// 않으면 -1 이다.
		int Run();
		// 앱이 꺼져 있을 때 장치 설정 INI 의 [device] 절 내용을 심는다.
		void SeedDeviceSettings(const std::string& _sLines);
		// 이 프로세스의 디스패처 창(유지보수 타이머의 주인). 없으면 nullptr 다.
		static HWND Dispatcher();

		CApplication& App();
		// 생성 순서의 창이다. 범위를 벗어나면 std::out_of_range 다.
		C_MAIN& Window(std::size_t _nIndex);
		std::size_t WindowCount();
		static void Pump();
		// 이 프로세스에 남은 메인 창 HWND 수.
		static std::size_t NativeMainWindowCount();

		std::string CreateDocument(const std::string& _sTitle, std::int64_t _nUpdatedAtUs);
		std::string CreateCard(const std::string& _sDocumentId, const std::string& _sBody);
		core::domain::S_CARD Card(const std::string& _sCardId);
		// 아래 셋은 실행 중인 앱의 저장소에서 읽는다.
		core::domain::S_DOCUMENT Document(const std::string& _sDocumentId);
		std::vector<core::domain::S_DRAFT> Drafts(const std::string& _sDocumentId);
		std::size_t RevisionCount(const std::string& _sCardId);
		// 휴지통 문서를 제품의 영구 삭제 서비스로 지운다. 발행은 하지 않는다.
		void PurgeDocument(const std::string& _sDocumentId);
		// 편집면에 글자를 WM_CHAR 로 넣는다.
		static void Type(C_MAIN& _Window, const std::wstring& _sText);
		static std::wstring StatusText(const C_MAIN& _Window);
		// 임시 DB 에 SQL 을 그대로 실행한다(장애 주입용 트리거 등).
		void Execute(const std::string& _sSql);

		// ---- 대역이 받은 호출 ----
		std::vector<S_APP_MESSAGE> Messages;
		std::vector<HWND> Fronted;
		// 창을 앞으로 가져오기 직전에 불린다.
		std::function<void(HWND)> OnBringToFront;
		C_DOCUMENT_PAGE::E_LEAVE_CHOICE LeaveChoice{ C_DOCUMENT_PAGE::E_LEAVE_CHOICE::Cancel };
		int nLeaveAsks{ 0 };
		int nAboutShown{ 0 };
		// 이탈 질문이 뜬 자리에서 불린다(답하기 전).
		std::function<void()> OnAskLeave;
		// 가져오기의 "파일 선택" 대역이다. PickOwners 는 선택 상자를 부른 창(대화 상자)이다.
		std::optional<std::wstring> sPickedImportFile;
		std::vector<HWND> PickOwners;
		// 이력 화면의 복구 확인 상자 답과 실패 알림 본문.
		bool bHistoryRestoreAnswer{ true };
		int nHistoryRestoreAsks{ 0 };
		std::vector<std::wstring> HistoryFailures;
		// 남은 초안 질문의 답이다. 비면 "나중에" 다.
		std::function<core::application::E_DRAFT_DISPOSITION(
			const core::application::S_DRAFT_RECOVERY_CANDIDATE&,
			C_DOCUMENT_PAGE::E_RECOVERY_CONTEXT)> OnAskRecovery;
		// 파일 대화상자 요청과 차례로 돌려줄 답이다. 답이 없으면 취소다.
		std::vector<S_FILE_PICK> FilePicks;
		std::vector<std::optional<S_PICKED_FILE>> FileAnswers;
		// 줄바꿈 선택의 답(참 = CRLF). 비면 취소다.
		std::optional<bool> NewlineAnswer{ false };
		int nNewlineAsks{ 0 };
		// 설정 창 실행기가 받은 창이다. 비어 있으면 띄우지 않고 지나간다.
		std::function<void(C_SETTINGS_DIALOG&, HINSTANCE, HWND)> OnRunSettings;
		// 문서 목록 대화상자의 대답. 기본은 거절·취소다.
		bool bDocumentConfirm{ false };
		std::optional<std::wstring> DocumentInput;
		// 확인·입력 상자가 뜬 제목(차례대로).
		std::vector<std::wstring> DocumentAsks;
		// 확인 상자 답을 정하기 직전과 입력 상자 답을 정하기 직전에 불린다.
		std::function<void()> OnDocumentAsk;
		// 카드 휴지통 대화상자 실행기가 받은 창이다. 비어 있으면 띄우지 않고 지나간다.
		std::function<void(C_CARD_TRASH_DIALOG&, HINSTANCE, HWND)> OnRunCardTrash;
		// 파일 결속 상자의 대역이다. 답을 정해 두고 호출을 센다(기본값은 취소·유지).
		std::optional<std::wstring> OpenPick;
		std::optional<std::wstring> SavePick;
		std::wstring sSaveDefaultName;
		C_DOCUMENT_PAGE::E_EXTERNAL_CHOICE ExternalChoice{ C_DOCUMENT_PAGE::E_EXTERNAL_CHOICE::Cancel };
		bool bReloadChanged{ false };
		bool bCopyImport{ false };
		int nOpenPicks{ 0 };
		int nSavePicks{ 0 };
		int nExternalAsks{ 0 };
		int nReloadAsks{ 0 };
		int nCopyAsks{ 0 };
		// 사본 가져오기 질문이 뜬 자리에서 상자의 소유 창(편집면)을 받는다(답하기 전).
		std::function<void(HWND)> OnAskCopyImport;

	private:
		S_APPLICATION_SERVICES services_();

		std::filesystem::path m_Root;
		S_APP_LOCATIONS m_Locations;
		std::unique_ptr<CApplication> m_App;
		std::optional<std::wstring> m_sSavedLocalAppData;
		bool m_bEnvironmentChanged{ false };
	};
}
