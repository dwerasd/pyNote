#pragma once

#include "pynote/core/application/drop_import_plan.h"
#include "pynote/core/application/import_pipeline.h"
#include "pynote/core/domain/models.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pynote::core::domain { class C_PARAGRAPH_PARSER; }
namespace pynote::core::storage { class C_DATABASE; }

// core 계층. 파이썬 원본 ui/import_dialog.py 의 ImportController 이식이다. 스레드 분담은
// 원본 그대로다 - 파일 읽기·문단 판정만 작업 스레드이고, DB 확정과 라우팅은 소유(UI)
// 스레드다. 두 스레드를 잇는 일은 주입 포트가 맡으므로 창 의존이 없다.

namespace pynote::core::application
{
	class C_CARD_SERVICE;

	enum class E_IMPORT_LOG_LEVEL { Warning, Error };

	// 성공하면 만든 카드를, 실패하면 원본 str(error) 에 해당하는 문구를 돌려준다.
	using ImportCardsCreator = std::function<bool(
		const std::string& _sDocumentId, const std::string& _sText,
		std::vector<domain::S_CARD>* _pOut, std::string* _psError)>;
	using ImportCompletionRouter = std::function<void(const std::string& _sRequestWindowId,
		const std::vector<domain::S_CARD>& _Cards)>;
	using ImportFailureRouter = std::function<void(const std::string& _sRequestWindowId,
		const std::string& _sMessage)>;
	using ImportTask = std::function<void()>;
	// 받은 작업을 작업 스레드에서 실행한다. 소유 스레드에서만 부른다.
	using ImportTaskRunner = std::function<void(ImportTask)>;
	// 작업 스레드에서 불러 소유 스레드에서 실행하게 한다. 폐기해도 된다(종료 중).
	using ImportOwnerPoster = std::function<void(ImportTask)>;
	// 소유 스레드뿐 아니라 작업 스레드(읽기·준비 실패 기록)에서도, 동시에 불릴 수 있다. 구현은
	// 스레드 안전해야 하고 작업 스레드를 모두 join 할 때까지 살아 있어야 한다.
	using ImportLogSink = std::function<void(E_IMPORT_LOG_LEVEL, const std::string&)>;

	struct S_IMPORT_CONTROLLER_PORTS
	{
		BoundedFileReader      Reader;
		ImportCardsCreator     Creator;
		ImportCompletionRouter CompletionRouter;
		ImportFailureRouter    FailureRouter;
		ImportTaskRunner       TaskRunner;
		ImportOwnerPoster      OwnerPoster;
		ImportLogSink          Log{};
	};

	// _Pipeline 과 그 파서는 작업 스레드가 읽으므로 실행 중인 작업이 모두 끝날 때까지 살아
	// 있어야 한다(작업 스레드를 소유한 쪽이 먼저 join 한다). Reader 도 같은 조건이다.
	// 컨트롤러가 먼저 사라지면 뒤늦게 도착한 결과는 버린다.
	class C_IMPORT_CONTROLLER
	{
	public:
		C_IMPORT_CONTROLLER(const C_IMPORT_PIPELINE& _Pipeline, S_IMPORT_CONTROLLER_PORTS _Ports);
		C_IMPORT_CONTROLLER(const C_IMPORT_CONTROLLER&) = delete;
		C_IMPORT_CONTROLLER& operator=(const C_IMPORT_CONTROLLER&) = delete;

		// 원본 imported/failed 신호 - 창별이 아니라 앱 전역 관찰 스트림이다.
		void SetImportedSink(std::function<void(const std::vector<domain::S_CARD>&)> _Sink);
		void SetFailedSink(std::function<void(const std::string&)> _Sink);

		// 요청 창·문서·경로를 시작 시점에 고정한다. 문서 ID 가 없거나 비면 작업 없이 실패다.
		void StartImport(const std::string& _sRequestWindowId,
			const std::optional<std::string>& _sDocumentId, const std::string& _sUtf8Path);
		// 신규 요청과 아직 DB 확정 전인 준비 결과를 폐기한다.
		void BeginShutdown() noexcept { m_bShuttingDown = true; }
		bool IsShuttingDown() const noexcept { return(m_bShuttingDown); }
		std::size_t PendingCount() const noexcept { return(m_nPending); }

	private:
		struct S_REQUEST
		{
			std::string sRequestWindowId;
			std::string sDocumentId;
			std::string sPath;
		};

		void commit_(const S_REQUEST& _Request, const std::string& _sText);
		void report_worker_failure_(const S_REQUEST& _Request, const std::string& _sMessage);
		void abandon_() noexcept;
		void report_failure_(const std::string& _sRequestWindowId, const std::string& _sMessage);
		void log_(E_IMPORT_LOG_LEVEL _eLevel, const std::string& _sMessage) const;

		const C_IMPORT_PIPELINE& m_Pipeline;
		S_IMPORT_CONTROLLER_PORTS m_Ports;
		std::function<void(const std::vector<domain::S_CARD>&)> m_Imported;
		std::function<void(const std::string&)> m_Failed;
		std::shared_ptr<int> m_Alive{ std::make_shared<int>(0) };
		std::size_t m_nPending{ 0 };
		bool m_bShuttingDown{ false };
	};

	// 원본 CardService.create_cards(source=IMPORT, split=False) 를 포트로 감싼다. 세 인자는
	// 반환한 함수보다 오래 살아야 한다.
	ImportCardsCreator MakeImportCardsCreator(C_CARD_SERVICE& _Service, storage::C_DATABASE& _Database,
		const domain::C_PARAGRAPH_PARSER& _Parser);
	// 편집기 파일 드롭(원본 _handle_files_dropped)의 카드 생성 포트다. _pCreated 에는 만든
	// 카드가 생성 순서대로 덧붙는다 - 목록 갱신과 CompleteDropImport 의 입력이다.
	ImportCardCreator MakeDropImportCardCreator(C_CARD_SERVICE& _Service, storage::C_DATABASE& _Database,
		const domain::C_PARAGRAPH_PARSER& _Parser, std::vector<domain::S_CARD>* _pCreated);
}
