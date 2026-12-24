#include "pynote/core/application/import_controller.h"

#include "pynote/core/application/card_service.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/storage/database.h"

#include <exception>
#include <utility>

namespace pynote::core::application
{
	namespace
	{
		std::string utf8(const char8_t* _pszText)
		{
			return(std::string(reinterpret_cast<const char*>(_pszText)));
		}

		// 원본 create_cards(source=IMPORT, split=False) 실패가 str(error) 로 내는 문구다.
		bool create_import_cards(C_CARD_SERVICE& _Service, storage::C_DATABASE& _Database,
			const domain::C_PARAGRAPH_PARSER& _Parser, const std::string& _sDocumentId,
			const std::string& _sText, domain::E_CAPTURE_OPERATION_SOURCE _eSource,
			std::vector<domain::S_CARD>* _pOut, std::string* _psError)
		{
			const E_CARD_SERVICE_RESULT eResult = _Service.CreateCards(_sDocumentId, _sText,
				_eSource, false, std::nullopt, _pOut);
			if (eResult == E_CARD_SERVICE_RESULT::Ok) { return(true); }
			if (eResult == E_CARD_SERVICE_RESULT::Invalid && _Parser.Split(_sText).empty())
			{
				*_psError = utf8(u8"빈 문자열 또는 공백만 있는 입력은 저장할 수 없습니다.");
			}
			else if (eResult == E_CARD_SERVICE_RESULT::NotFound)
			{
				// 원본은 KeyError 라 str(error) 가 작은따옴표로 감싼 문구다.
				// CEILING: 작은따옴표·제어 문자가 든 문서 ID 의 repr 이스케이프는 재현하지
				// 않는다(ID 는 UUID). 사용자 지정 ID 가 생기면 repr 규칙을 옮긴다.
				*_psError = "'" + utf8(u8"존재하지 않는 문서입니다: ") + _sDocumentId + "'";
			}
			else
			{
				*_psError = _Database.LastError().empty()
					? utf8(u8"카드를 저장하지 못했습니다.") : _Database.LastError();
			}
			return(false);
		}
	}

	C_IMPORT_CONTROLLER::C_IMPORT_CONTROLLER(const C_IMPORT_PIPELINE& _Pipeline,
		S_IMPORT_CONTROLLER_PORTS _Ports)
		: m_Pipeline(_Pipeline), m_Ports(std::move(_Ports))
	{
	}

	void C_IMPORT_CONTROLLER::SetImportedSink(
		std::function<void(const std::vector<domain::S_CARD>&)> _Sink)
	{
		m_Imported = std::move(_Sink);
	}

	void C_IMPORT_CONTROLLER::SetFailedSink(std::function<void(const std::string&)> _Sink)
	{
		m_Failed = std::move(_Sink);
	}

	void C_IMPORT_CONTROLLER::StartImport(const std::string& _sRequestWindowId,
		const std::optional<std::string>& _sDocumentId, const std::string& _sUtf8Path)
	{
		if (m_bShuttingDown)
		{
			this->log_(E_IMPORT_LOG_LEVEL::Warning,
				utf8(u8"종료 중인 가져오기 요청을 시작하지 않습니다: window=") + _sRequestWindowId);
			return;
		}
		if (!_sDocumentId || _sDocumentId->empty())
		{
			this->log_(E_IMPORT_LOG_LEVEL::Error, utf8(u8"가져오기 대상 문서 확인에 실패했습니다."));
			this->report_failure_(_sRequestWindowId, utf8(u8"가져올 활성 문서가 없습니다."));
			return;
		}

		const S_REQUEST Request{ _sRequestWindowId, *_sDocumentId, _sUtf8Path };
		// 작업 스레드는 this 를 건드리지 않는다 - 게시된 람다만 소유 스레드에서 토큰을 보고 쓴다.
		ImportTask Task = [this, pPipeline = &m_Pipeline, Reader = m_Ports.Reader,
			Poster = m_Ports.OwnerPoster, Log = m_Ports.Log,
			Alive = std::weak_ptr<int>(m_Alive), Request]()
		{
			S_IMPORT_PREPARATION Preparation;
			std::string sFailure;
			try
			{
				std::string sReadError;
				const E_IMPORT_RESULT eResult =
					pPipeline->PrepareFile(Request.sPath, Reader, &Preparation, &sReadError);
				switch (eResult)
				{
				case E_IMPORT_RESULT::Ok:
					break;
				case E_IMPORT_RESULT::FileTooLarge:
					sFailure = utf8(u8"파일당 4 MiB 상한을 초과했습니다.");
					break;
				case E_IMPORT_RESULT::Blank:
					sFailure = utf8(u8"가져올 비어 있지 않은 문단이 없습니다.");
					break;
				default:
					sFailure = utf8(u8"파일을 가져올 수 없습니다. "
						u8"파일을 읽을 수 있는지, 가져올 내용이 비어 있지 않은지 확인하세요.");
					break;
				}
				if (!sFailure.empty() && Log)
				{
					Log(E_IMPORT_LOG_LEVEL::Error,
						utf8(u8"가져오기 파일 준비에 실패했습니다: ") + Request.sPath
						+ (sReadError.empty() ? std::string() : " (" + sReadError + ")"));
				}
			}
			catch (const std::exception& Error)
			{
				// 원본 worker 가 잡지 않는 예외(ValueError·OSError 밖)는 신호 없이 끝난다.
				if (Log)
				{
					Log(E_IMPORT_LOG_LEVEL::Error,
						utf8(u8"가져오기 파일 준비에 실패했습니다: ") + Request.sPath + " (" + Error.what() + ")");
				}
				Poster([this, Alive]() { if (!Alive.expired()) { this->abandon_(); } });
				return;
			}
			Poster([this, Alive, Request, sText = std::move(Preparation.sText), sFailure]()
			{
				if (Alive.expired()) { return; }
				if (sFailure.empty()) { this->commit_(Request, sText); }
				else { this->report_worker_failure_(Request, sFailure); }
			});
		};

		++m_nPending;
		try
		{
			m_Ports.TaskRunner(std::move(Task));
		}
		catch (const std::exception& Error)
		{
			this->abandon_();
			this->log_(E_IMPORT_LOG_LEVEL::Error,
				utf8(u8"가져오기 작업을 시작하지 못했습니다: ") + Error.what());
			this->report_failure_(_sRequestWindowId, utf8(u8"파일을 가져올 수 없습니다. "
				u8"파일을 읽을 수 있는지, 가져올 내용이 비어 있지 않은지 확인하세요."));
		}
	}

	void C_IMPORT_CONTROLLER::commit_(const S_REQUEST& _Request, const std::string& _sText)
	{
		this->abandon_();
		if (m_bShuttingDown)
		{
			this->log_(E_IMPORT_LOG_LEVEL::Warning,
				utf8(u8"종료 중인 가져오기 준비 결과를 폐기합니다: window=") + _Request.sRequestWindowId);
			return;
		}
		std::vector<domain::S_CARD> Cards;
		std::string sError;
		bool bCreated = false;
		try
		{
			bCreated = m_Ports.Creator(_Request.sDocumentId, _sText, &Cards, &sError);
		}
		catch (const std::exception& Error)
		{
			sError = Error.what();
		}
		if (!bCreated)
		{
			this->log_(E_IMPORT_LOG_LEVEL::Error,
				utf8(u8"가져온 카드의 DB 저장에 실패했습니다.") + " (" + sError + ")");
			this->report_failure_(_Request.sRequestWindowId, sError);
			return;
		}
		m_Ports.CompletionRouter(_Request.sRequestWindowId, Cards);
		if (m_Imported) { m_Imported(Cards); }
	}

	void C_IMPORT_CONTROLLER::report_worker_failure_(const S_REQUEST& _Request,
		const std::string& _sMessage)
	{
		this->abandon_();
		if (m_bShuttingDown)
		{
			this->log_(E_IMPORT_LOG_LEVEL::Warning,
				utf8(u8"종료 중인 가져오기 실패 결과를 폐기합니다: window=") + _Request.sRequestWindowId);
			return;
		}
		this->report_failure_(_Request.sRequestWindowId, _sMessage);
	}

	void C_IMPORT_CONTROLLER::abandon_() noexcept
	{
		if (m_nPending > 0) { --m_nPending; }
	}

	void C_IMPORT_CONTROLLER::report_failure_(const std::string& _sRequestWindowId,
		const std::string& _sMessage)
	{
		if (m_Failed) { m_Failed(_sMessage); }
		m_Ports.FailureRouter(_sRequestWindowId, _sMessage);
	}

	void C_IMPORT_CONTROLLER::log_(E_IMPORT_LOG_LEVEL _eLevel, const std::string& _sMessage) const
	{
		if (m_Ports.Log) { m_Ports.Log(_eLevel, _sMessage); }
	}

	ImportCardsCreator MakeImportCardsCreator(C_CARD_SERVICE& _Service, storage::C_DATABASE& _Database,
		const domain::C_PARAGRAPH_PARSER& _Parser)
	{
		return([&_Service, &_Database, &_Parser](const std::string& _sDocumentId, const std::string& _sText,
			std::vector<domain::S_CARD>* _pOut, std::string* _psError)
		{
			return(create_import_cards(_Service, _Database, _Parser, _sDocumentId, _sText,
				domain::E_CAPTURE_OPERATION_SOURCE::Import, _pOut, _psError));
		});
	}

	ImportCardCreator MakeDropImportCardCreator(C_CARD_SERVICE& _Service, storage::C_DATABASE& _Database,
		const domain::C_PARAGRAPH_PARSER& _Parser, std::vector<domain::S_CARD>* _pCreated)
	{
		return([&_Service, &_Database, &_Parser, _pCreated](const std::string& _sDocumentId,
			const std::string& _sText, domain::E_CAPTURE_OPERATION_SOURCE _eSource,
			std::string* _psCardId, std::string* _psError)
		{
			std::vector<domain::S_CARD> Cards;
			try
			{
				if (!create_import_cards(_Service, _Database, _Parser, _sDocumentId, _sText, _eSource,
					&Cards, _psError))
				{
					return(false);
				}
			}
			catch (const std::exception& Error)
			{
				// 원본은 파일마다 모든 예외를 잡아 다음 파일을 계속 처리한다.
				*_psError = Error.what();
				return(false);
			}
			if (Cards.size() != 1)
			{
				*_psError = utf8(u8"카드가 정확히 한 장 생성되지 않았습니다.");
				return(false);
			}
			*_psCardId = Cards.front().sId;
			_pCreated->push_back(std::move(Cards.front()));
			return(true);
		});
	}
}
