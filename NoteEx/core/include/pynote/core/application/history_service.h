#pragma once

#include "pynote/core/domain/diffing.h"
#include "pynote/core/domain/models.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace pynote::core::storage { class C_DATABASE; class C_REPOSITORIES; }

// core 계층. 파이썬 원본 application/history_service.py 이식이다.

namespace pynote::core::application
{
	enum class E_HISTORY_RESULT { Ok, NotFound, Invalid, Conflict, Failed };

	struct S_RESTORE_RESULT
	{
		domain::S_CARD          Card;
		domain::S_EDIT_EVENT    Event;
		domain::S_CARD_REVISION Revision;
	};

	using HistoryClock = std::function<std::int64_t()>;
	using HistoryIdFactory = std::function<std::string()>;

	// 실패하면 _pOut 은 그대로이고 사유는 연결의 LastError() 에 남는다.
	class C_HISTORY_SERVICE
	{
	public:
		C_HISTORY_SERVICE(storage::C_DATABASE& _Database, storage::C_REPOSITORIES& _Repositories,
			HistoryClock _Clock, HistoryIdFactory _IdFactory);

		E_HISTORY_RESULT ListDocumentEvents(const std::string& _sDocumentId, std::vector<domain::S_EDIT_EVENT>* _pOut);
		E_HISTORY_RESULT ListCardRevisions(const std::string& _sCardId, std::vector<domain::S_CARD_REVISION>* _pOut);
		E_HISTORY_RESULT GetRevision(const std::string& _sRevisionId, domain::S_CARD_REVISION* _pOut);
		E_HISTORY_RESULT DiffRevisions(const std::string& _sBeforeRevisionId,
			const std::string& _sAfterRevisionId, domain::S_TEXT_DIFF* _pOut);
		E_HISTORY_RESULT Restore(const std::string& _sCardId, const std::string& _sTargetRevisionId,
			S_RESTORE_RESULT* _pOut);
		E_HISTORY_RESULT AssertCardRevisionInvariant(const std::string& _sCardId);

	private:
		E_HISTORY_RESULT require_active_card_(const std::string& _sCardId, domain::S_CARD* _pOut);
		// 복구 대상이 이 카드의 현재 아닌 리비전이고 불변조건·해시가 맞는지 원본 순서대로 본다.
		E_HISTORY_RESULT require_restorable_(const domain::S_CARD& _Card, const std::string& _sTargetRevisionId,
			domain::S_CARD_REVISION* _pTarget);

		storage::C_DATABASE&     m_Database;
		storage::C_REPOSITORIES& m_Repositories;
		HistoryClock             m_Clock;
		HistoryIdFactory         m_IdFactory;
	};
}
