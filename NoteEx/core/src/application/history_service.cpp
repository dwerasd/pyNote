#include "pynote/core/application/history_service.h"

#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/core/text/json_value.h"

#include <sqlite3/sqlite3.h>

#include <algorithm>
#include <utility>

namespace pynote::core::application
{
	namespace
	{
		E_HISTORY_RESULT from_repo(storage::E_REPO_RESULT _eResult)
		{
			switch (_eResult) {
			case storage::E_REPO_RESULT::Ok: return E_HISTORY_RESULT::Ok;
			case storage::E_REPO_RESULT::NotFound: return E_HISTORY_RESULT::NotFound;
			case storage::E_REPO_RESULT::Invalid: return E_HISTORY_RESULT::Invalid;
			case storage::E_REPO_RESULT::CasConflict: return E_HISTORY_RESULT::Conflict;
			default: return E_HISTORY_RESULT::Failed;
			}
		}
	}

	C_HISTORY_SERVICE::C_HISTORY_SERVICE(storage::C_DATABASE& _Database,
		storage::C_REPOSITORIES& _Repositories, HistoryClock _Clock, HistoryIdFactory _IdFactory)
		: m_Database(_Database), m_Repositories(_Repositories),
		  m_Clock(std::move(_Clock)), m_IdFactory(std::move(_IdFactory))
	{
	}

	E_HISTORY_RESULT C_HISTORY_SERVICE::ListDocumentEvents(const std::string& _sDocumentId,
		std::vector<domain::S_EDIT_EVENT>* _pOut)
	{
		domain::S_DOCUMENT Document;
		auto result = m_Repositories.GetDocument(_sDocumentId, &Document);
		if (result == storage::E_REPO_RESULT::NotFound) {
			m_Database.SetLastError("존재하지 않는 문서입니다: " + _sDocumentId);
		}
		if (result != storage::E_REPO_RESULT::Ok) { return from_repo(result); }
		std::vector<domain::S_EDIT_EVENT> Events;
		result = m_Repositories.ListEvents(_sDocumentId, &Events);
		if (result != storage::E_REPO_RESULT::Ok) { return from_repo(result); }
		std::reverse(Events.begin(), Events.end());
		*_pOut = std::move(Events);
		return E_HISTORY_RESULT::Ok;
	}

	E_HISTORY_RESULT C_HISTORY_SERVICE::ListCardRevisions(const std::string& _sCardId,
		std::vector<domain::S_CARD_REVISION>* _pOut)
	{
		domain::S_CARD Card;
		auto result = m_Repositories.GetCard(_sCardId, &Card);
		if (result == storage::E_REPO_RESULT::NotFound) {
			m_Database.SetLastError("존재하지 않는 카드입니다: " + _sCardId);
		}
		if (result != storage::E_REPO_RESULT::Ok) { return from_repo(result); }
		std::vector<domain::S_CARD_REVISION> Revisions;
		result = m_Repositories.ListRevisions(_sCardId, &Revisions);
		if (result != storage::E_REPO_RESULT::Ok) { return from_repo(result); }
		std::reverse(Revisions.begin(), Revisions.end());
		*_pOut = std::move(Revisions);
		return E_HISTORY_RESULT::Ok;
	}

	E_HISTORY_RESULT C_HISTORY_SERVICE::GetRevision(const std::string& _sRevisionId,
		domain::S_CARD_REVISION* _pOut)
	{
		domain::S_CARD_REVISION Revision;
		const auto result = m_Repositories.GetRevision(_sRevisionId, &Revision);
		if (result == storage::E_REPO_RESULT::NotFound) {
			m_Database.SetLastError("존재하지 않는 리비전입니다: " + _sRevisionId);
		}
		if (result != storage::E_REPO_RESULT::Ok) { return from_repo(result); }
		*_pOut = std::move(Revision);
		return E_HISTORY_RESULT::Ok;
	}

	E_HISTORY_RESULT C_HISTORY_SERVICE::DiffRevisions(const std::string& _sBeforeRevisionId,
		const std::string& _sAfterRevisionId, domain::S_TEXT_DIFF* _pOut)
	{
		domain::S_CARD_REVISION Before;
		auto result = this->GetRevision(_sBeforeRevisionId, &Before);
		if (result != E_HISTORY_RESULT::Ok) { return result; }
		domain::S_CARD_REVISION After;
		result = this->GetRevision(_sAfterRevisionId, &After);
		if (result != E_HISTORY_RESULT::Ok) { return result; }
		if (Before.sCardId != After.sCardId) {
			m_Database.SetLastError("서로 다른 카드의 리비전은 비교할 수 없습니다.");
			return E_HISTORY_RESULT::Invalid;
		}
		*_pOut = domain::DiffText(Before.sBody, After.sBody);
		return E_HISTORY_RESULT::Ok;
	}

	E_HISTORY_RESULT C_HISTORY_SERVICE::require_active_card_(const std::string& _sCardId,
		domain::S_CARD* _pOut)
	{
		const auto result = m_Repositories.GetCard(_sCardId, _pOut);
		if (result == storage::E_REPO_RESULT::NotFound
			|| (result == storage::E_REPO_RESULT::Ok && _pOut->nDeletedAtUs.has_value())) {
			m_Database.SetLastError("활성 카드가 아닙니다: " + _sCardId);
			return E_HISTORY_RESULT::NotFound;
		}
		return from_repo(result);
	}

	E_HISTORY_RESULT C_HISTORY_SERVICE::require_restorable_(const domain::S_CARD& _Card,
		const std::string& _sTargetRevisionId, domain::S_CARD_REVISION* _pTarget)
	{
		auto result = this->GetRevision(_sTargetRevisionId, _pTarget);
		if (result != E_HISTORY_RESULT::Ok) { return result; }
		if (_pTarget->sCardId != _Card.sId) {
			m_Database.SetLastError("다른 카드의 리비전으로 복구할 수 없습니다.");
			return E_HISTORY_RESULT::Invalid;
		}
		if (std::optional<std::string>(_pTarget->sId) == _Card.sCurrentRevisionId) {
			m_Database.SetLastError("현재 리비전은 복구 대상이 될 수 없습니다.");
			return E_HISTORY_RESULT::Invalid;
		}
		result = this->AssertCardRevisionInvariant(_Card.sId);
		if (result != E_HISTORY_RESULT::Ok) { return result; }
		if (storage::TextHash(_pTarget->sBody) != _pTarget->sBodyHash) {
			m_Database.SetLastError("복구 대상 리비전의 해시가 일치하지 않습니다: " + _pTarget->sId);
			return E_HISTORY_RESULT::Failed;
		}
		return E_HISTORY_RESULT::Ok;
	}

	E_HISTORY_RESULT C_HISTORY_SERVICE::Restore(const std::string& _sCardId,
		const std::string& _sTargetRevisionId, S_RESTORE_RESULT* _pOut)
	{
		domain::S_CARD Card;
		auto result = this->require_active_card_(_sCardId, &Card);
		if (result != E_HISTORY_RESULT::Ok) { return result; }
		domain::S_CARD_REVISION Target;
		result = this->require_restorable_(Card, _sTargetRevisionId, &Target);
		if (result != E_HISTORY_RESULT::Ok) { return result; }
		if (!Card.sCurrentRevisionId.has_value()) {
			m_Database.SetLastError("카드의 현재 리비전이 없습니다: " + Card.sId);
			return E_HISTORY_RESULT::Failed;
		}
		const std::string expected = *Card.sCurrentRevisionId;

		const std::int64_t restoredAt = m_Clock();
		const std::string revisionId = m_IdFactory();
		domain::S_EDIT_EVENT StoredEvent;
		domain::S_CARD_REVISION Revision;
		domain::S_CARD Restored;
		{
			storage::C_TRANSACTION Transaction(m_Database);
			if (!Transaction.IsActive()) {
				if (m_Database.IsOpen() && ::sqlite3_get_autocommit(m_Database.Handle()) == 0) {
					m_Database.SetLastError("중첩 트랜잭션은 지원하지 않습니다.");
				}
				return E_HISTORY_RESULT::Failed;
			}
			result = this->require_active_card_(_sCardId, &Card);
			if (result != E_HISTORY_RESULT::Ok) { return result; }
			if (Card.sCurrentRevisionId != std::optional<std::string>(expected)) {
				m_Database.SetLastError("복구 기준 리비전이 변경되었습니다: " + _sCardId);
				return E_HISTORY_RESULT::Conflict;
			}
			result = this->require_restorable_(Card, _sTargetRevisionId, &Target);
			if (result != E_HISTORY_RESULT::Ok) { return result; }

			text::S_JSON_VALUE Details;
			Details.eKind = text::E_JSON_KIND::Object;
			Details.Set("target_revision_id", text::JsonString(Target.sId));
			Details.Set("previous_revision_id", text::JsonString(expected));
			domain::S_EDIT_EVENT Event;
			Event.sEventId = m_IdFactory(); Event.sDocumentId = Card.sDocumentId; Event.sCardId = Card.sId;
			Event.eEventType = domain::E_EVENT_TYPE::Restore; Event.eSource = domain::E_EVENT_SOURCE::Restore;
			Event.nOccurredAtUs = restoredAt;
			Event.sDetailsJson = text::JsonDump(Details, text::E_JSON_STYLE::Compact);
			auto repoResult = m_Repositories.CreateEvent(Event, &StoredEvent);
			if (repoResult != storage::E_REPO_RESULT::Ok) { return from_repo(repoResult); }

			Revision.sId = revisionId;
			Revision.sCardId = Card.sId;
			Revision.nEventSeq = *StoredEvent.nEventSeq;
			Revision.sParentRevisionId = expected;
			Revision.sBody = Target.sBody;
			Revision.sBodyHash = Target.sBodyHash;
			Revision.eSource = domain::E_REVISION_SOURCE::Restore;
			Revision.nCreatedAtUs = restoredAt;
			repoResult = m_Repositories.CreateRevision(Revision);
			if (repoResult != storage::E_REPO_RESULT::Ok) { return from_repo(repoResult); }

			Restored = Card;
			Restored.eSource = domain::E_CARD_SOURCE::Restore;
			Restored.sBody = Revision.sBody;
			Restored.sBodyHash = Revision.sBodyHash;
			Restored.sCurrentRevisionId = Revision.sId;
			Restored.nUpdatedAtUs = restoredAt;
			repoResult = m_Repositories.AdvanceCardRevision(Restored, expected);
			if (repoResult != storage::E_REPO_RESULT::Ok) { return from_repo(repoResult); }
			repoResult = m_Repositories.TouchDocument(Card.sDocumentId, restoredAt);
			if (repoResult != storage::E_REPO_RESULT::Ok) { return from_repo(repoResult); }
			if (!Transaction.Commit()) { return E_HISTORY_RESULT::Failed; }
		}

		// 커밋 뒤 확인이 실패해도 커밋은 남는다(원본과 같다).
		result = this->AssertCardRevisionInvariant(Restored.sId);
		if (result != E_HISTORY_RESULT::Ok) { return result; }
		*_pOut = S_RESTORE_RESULT{ std::move(Restored), std::move(StoredEvent), std::move(Revision) };
		return E_HISTORY_RESULT::Ok;
	}

	E_HISTORY_RESULT C_HISTORY_SERVICE::AssertCardRevisionInvariant(const std::string& _sCardId)
	{
		domain::S_CARD Card;
		auto result = m_Repositories.GetCard(_sCardId, &Card);
		if (result == storage::E_REPO_RESULT::NotFound) {
			m_Database.SetLastError("존재하지 않는 카드입니다: " + _sCardId);
		}
		if (result != storage::E_REPO_RESULT::Ok) { return from_repo(result); }
		if (!Card.sCurrentRevisionId.has_value()) {
			m_Database.SetLastError("카드의 현재 리비전이 없습니다: " + _sCardId);
			return E_HISTORY_RESULT::Failed;
		}
		domain::S_CARD_REVISION Revision;
		result = m_Repositories.GetRevision(*Card.sCurrentRevisionId, &Revision);
		if (result == storage::E_REPO_RESULT::NotFound
			|| (result == storage::E_REPO_RESULT::Ok && Revision.sCardId != Card.sId)) {
			m_Database.SetLastError("카드의 현재 리비전 연결이 올바르지 않습니다: " + _sCardId);
			return E_HISTORY_RESULT::Failed;
		}
		if (result != storage::E_REPO_RESULT::Ok) { return from_repo(result); }
		const std::string actual = storage::TextHash(Card.sBody);
		if (Card.sBody != Revision.sBody || Card.sBodyHash != Revision.sBodyHash || Card.sBodyHash != actual) {
			m_Database.SetLastError("카드와 현재 리비전의 본문·해시가 일치하지 않습니다: " + _sCardId);
			return E_HISTORY_RESULT::Failed;
		}
		return E_HISTORY_RESULT::Ok;
	}
}
