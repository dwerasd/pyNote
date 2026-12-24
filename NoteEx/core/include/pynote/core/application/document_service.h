#pragma once

#include "pynote/core/domain/models.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace pynote::core::storage { class C_DATABASE; class C_REPOSITORIES; }

// core 계층. 파이썬 원본 application/document_service.py 이식이다.

namespace pynote::core::application
{
	enum class E_DOCUMENT_RESULT { Ok, Invalid, Failed };

	using DocumentClock = std::function<std::int64_t()>;
	using DocumentIdFactory = std::function<std::string()>;

	// 트랜잭션을 열지 않는다(원본은 단일 INSERT). 실패하면 _pOut 은 그대로이고 사유는 LastError() 에 남는다.
	class C_DOCUMENT_SERVICE
	{
	public:
		C_DOCUMENT_SERVICE(storage::C_DATABASE& _Database, storage::C_REPOSITORIES& _Repositories,
			DocumentClock _Clock, DocumentIdFactory _IdFactory);

		E_DOCUMENT_RESULT NextDefaultTitle(std::string* _pOut);
		E_DOCUMENT_RESULT CreateDocument(const std::optional<std::string>& _sTitle, domain::S_DOCUMENT* _pOut);

	private:
		storage::C_DATABASE&     m_Database;
		storage::C_REPOSITORIES& m_Repositories;
		DocumentClock            m_Clock;
		DocumentIdFactory        m_IdFactory;
	};
}
