#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pynote::core::storage { class C_DATABASE; class C_REPOSITORIES; }

// core 계층. 파이썬 원본 application/purge_service.py 이식이다.

namespace pynote::core::application
{
	enum class E_PURGE_RESULT { Ok, NotFound, Invalid, Failed };
	enum class E_PURGE_TARGET_KIND { Card, Document };

	struct S_PURGE_RESULT
	{
		std::string         sTargetId;
		E_PURGE_TARGET_KIND eTargetKind{ E_PURGE_TARGET_KIND::Card };
		std::int64_t        nPurgedCardCount{ 0 };
		std::int64_t        nRedactedEventCount{ 0 };
		std::int64_t        nRedactedOperationCount{ 0 };
	};

	using PurgeClock = std::function<std::int64_t()>;

	inline constexpr char8_t PURGE_REDACTED_MARKER[] = u8"[purge로 소거됨]";

	// 보존 기간이 지난 휴지통 항목만 FK 제약 순서를 지켜 완전 삭제한다. 실패하면 _pOut 은 그대로이고
	// 사유는 연결의 LastError() 에 남는다.
	class C_PURGE_SERVICE
	{
	public:
		C_PURGE_SERVICE(storage::C_DATABASE& _Database, storage::C_REPOSITORIES& _Repositories, PurgeClock _Clock);

		E_PURGE_RESULT PurgeCard(const std::string& _sCardId, std::int64_t _nRetentionDays, S_PURGE_RESULT* _pOut);
		E_PURGE_RESULT PurgeDocument(const std::string& _sDocumentId, std::int64_t _nRetentionDays, S_PURGE_RESULT* _pOut);

	private:
		E_PURGE_RESULT require_expired_(const std::optional<std::int64_t>& _nDeletedAtUs,
			std::int64_t _nRetentionDays, const char* _pszLabel);
		E_PURGE_RESULT fail_nested_();
		E_PURGE_RESULT clear_card_ui_references_(const std::string& _sCardId,
			const std::vector<std::string>& _RevisionIds, std::int64_t _nUpdatedAtUs);
		E_PURGE_RESULT redact_shared_events_(const std::vector<std::int64_t>& _EventSeqs,
			const std::string& _sCardId, const std::vector<std::string>& _Secrets,
			std::int64_t _nRedactedAtUs, std::int64_t* _pRedacted);
		E_PURGE_RESULT redact_operation_(const std::string& _sOperationId, std::int64_t _nRedactedAtUs,
			std::int64_t* _pRedacted);
		E_PURGE_RESULT remove_document_from_workspace_(const std::string& _sDocumentId);

		storage::C_DATABASE&     m_Database;
		storage::C_REPOSITORIES& m_Repositories;
		PurgeClock               m_Clock;
	};
}
