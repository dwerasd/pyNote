#pragma once

#include <catch_amalgamated.hpp>

#include "pynote/core/domain/events.h"
#include "pynote/core/domain/models.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"

#include <sqlite3/sqlite3.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// 구판 분할·병합 그래프 시드다. 파이썬 원본 tests/integration/conftest.py 의
// legacy_graph_factory 픽스처를 그대로 옮긴 것이다 - 현행 서비스는 이 모양을 만들지 않지만
// 이전 판이 저장한 데이터베이스에는 남아 있어 검사·purge 가 받아들여야 한다. id, 본문,
// 위치, 시각, 상세 JSON 바이트, 이벤트 순서, capture 순번 발급 문장까지 원본과 같다.

namespace legacy_graph_support
{
	namespace domain  = pynote::core::domain;
	namespace storage = pynote::core::storage;

	// 원본 LegacyTransformationGraph.
	struct S_LEGACY_TRANSFORMATION_GRAPH
	{
		std::vector<domain::S_CARD> Parents;
		std::vector<domain::S_CARD> Children;
		domain::S_EDIT_EVENT        TransformationEvent;
		std::string                 sOperationId;
	};

	namespace detail
	{
		// 좁은 리터럴은 이 기계에서 CP949 로 컴파일되므로 저장할 한국어는 u8 로 쓴다.
		inline std::string utf8(const char8_t* _pszText)
		{
			return(std::string(reinterpret_cast<const char*>(_pszText)));
		}

		// 원본 json.dumps(separators=(",", ":")) 의 문자열 배열 모양이다. 여기 들어오는 값은
		// ASCII id 뿐이라 이스케이프가 필요 없다.
		inline std::string json_string_array(const std::vector<std::string>& _Values)
		{
			std::string sOut = "[";
			for (std::size_t i = 0; i < _Values.size(); ++i)
			{
				if (i != 0) { sOut += ","; }
				sOut += "\"" + _Values[i] + "\"";
			}
			return(sOut + "]");
		}

		inline std::string json_int_array(const std::vector<std::int64_t>& _Values)
		{
			std::string sOut = "[";
			for (std::size_t i = 0; i < _Values.size(); ++i)
			{
				if (i != 0) { sOut += ","; }
				sOut += std::to_string(_Values[i]);
			}
			return(sOut + "]");
		}

		// 원본이 쓰는 것과 같은 UPDATE ... RETURNING 문장이다.
		inline std::int64_t issue_capture_sequence(storage::C_DATABASE& _Database)
		{
			sqlite3_stmt* pStmt = nullptr;
			REQUIRE(::sqlite3_prepare_v2(
				_Database.Handle(),
				"UPDATE counters "
				"SET next_value = next_value + 1 "
				"WHERE name = 'capture' "
				"RETURNING next_value - 1",
				-1, &pStmt, nullptr) == SQLITE_OK);
			REQUIRE(::sqlite3_step(pStmt) == SQLITE_ROW);
			const std::int64_t nValue = ::sqlite3_column_int64(pStmt, 0);
			REQUIRE(::sqlite3_step(pStmt) == SQLITE_DONE);
			::sqlite3_finalize(pStmt);
			return(nValue);
		}
	}

	inline S_LEGACY_TRANSFORMATION_GRAPH seed_legacy_graph(
		storage::C_DATABASE&            _Database,
		storage::C_REPOSITORIES&        _Repositories,
		const std::string&              _sDocumentId,
		const std::string&              _sPrefix,
		domain::E_LINEAGE_RELATION_TYPE _eRelationType)
	{
		const bool bSplit = (_eRelationType == domain::E_LINEAGE_RELATION_TYPE::Split);

		std::vector<std::string> ParentBodies;
		std::vector<std::string> ChildBodies;
		if (bSplit)
		{
			ParentBodies = { detail::utf8(u8"민감 A\n\n민감 B") };
			ChildBodies  = { detail::utf8(u8"민감 A"), detail::utf8(u8"민감 B") };
		}
		else
		{
			ParentBodies = { detail::utf8(u8"민감 A"), detail::utf8(u8"민감 B") };
			ChildBodies  = { detail::utf8(u8"민감 A\n민감 B") };
		}
		const auto eOperationSource = bSplit ? domain::E_CAPTURE_OPERATION_SOURCE::Split
			: domain::E_CAPTURE_OPERATION_SOURCE::Merge;
		const auto eCardSource = bSplit ? domain::E_CARD_SOURCE::Split : domain::E_CARD_SOURCE::Merge;
		const auto eRevisionSource = bSplit ? domain::E_REVISION_SOURCE::Split
			: domain::E_REVISION_SOURCE::Merge;
		const auto eEventType = bSplit ? domain::E_EVENT_TYPE::Split : domain::E_EVENT_TYPE::Merge;
		const auto eSplitPolicy = bSplit ? domain::E_SPLIT_POLICY::SplitByBlankLine
			: domain::E_SPLIT_POLICY::Keep;
		const std::string sMode = bSplit ? "blank_line" : "merge";

		domain::S_NEW_CAPTURE_OPERATION SourceOperation;
		SourceOperation.sId          = _sPrefix + "-source-operation";
		SourceOperation.sDocumentId  = _sDocumentId;
		SourceOperation.eSource      = domain::E_CAPTURE_OPERATION_SOURCE::Paste;
		SourceOperation.eSplitPolicy = domain::E_SPLIT_POLICY::Keep;
		SourceOperation.nCreatedAtUs = 10;

		std::vector<domain::S_NEW_CARD> SourceCards;
		for (std::size_t i = 0; i < ParentBodies.size(); ++i)
		{
			const std::string sIndex = std::to_string(i + 1);
			domain::S_NEW_CARD Card;
			Card.sId             = _sPrefix + "-parent-" + sIndex;
			Card.sRevisionId     = _sPrefix + "-parent-revision-" + sIndex;
			Card.sEventId        = _sPrefix + "-parent-event-" + sIndex;
			Card.nPositionKey    = static_cast<std::int64_t>(i + 1) * 1024;
			Card.sBody           = ParentBodies[i];
			Card.eCardSource     = domain::E_CARD_SOURCE::Paste;
			Card.eEventSource    = domain::E_EVENT_SOURCE::Paste;
			Card.eRevisionSource = domain::E_REVISION_SOURCE::Edit;
			Card.nCreatedAtUs    = 10;
			SourceCards.push_back(Card);
		}

		S_LEGACY_TRANSFORMATION_GRAPH Graph;
		REQUIRE(_Repositories.CreateCards(SourceOperation, SourceCards, &Graph.Parents)
			== storage::E_REPO_RESULT::Ok);
		for (const domain::S_CARD& Parent : Graph.Parents)
		{
			REQUIRE(Parent.sCurrentRevisionId.has_value());
		}

		Graph.sOperationId = _sPrefix + "-transformation-operation";

		std::vector<std::string> ChildIds;
		for (std::size_t i = 0; i < ChildBodies.size(); ++i)
		{
			ChildIds.push_back(_sPrefix + "-child-" + std::to_string(i + 1));
		}

		std::vector<std::string>  ParentIds;
		std::vector<std::string>  ParentRevisionIds;
		std::vector<std::int64_t> ParentPositions;
		for (const domain::S_CARD& Parent : Graph.Parents)
		{
			ParentIds.push_back(Parent.sId);
			ParentRevisionIds.push_back(*Parent.sCurrentRevisionId);
			ParentPositions.push_back(Parent.nPositionKey);
		}

		std::string sDetails = "{\"mode\":\"" + sMode + "\""
			+ ",\"parent_card_ids\":" + detail::json_string_array(ParentIds)
			+ ",\"parent_revision_ids\":" + detail::json_string_array(ParentRevisionIds)
			+ ",\"child_card_ids\":" + detail::json_string_array(ChildIds)
			+ ",\"original_position_keys\":" + detail::json_int_array(ParentPositions)
			+ ",\"left_neighbor_id\":null,\"right_neighbor_id\":null";
		// 병합만 separator 를 싣는다. 값은 개행 한 글자이고 JSON 에서는 역슬래시-n 두 바이트다.
		if (!bSplit) { sDetails += ",\"separator\":\"\\n\""; }
		sDetails += "}";

		storage::C_TRANSACTION Transaction(_Database);
		REQUIRE(Transaction.IsActive());

		domain::S_CAPTURE_OPERATION Operation;
		Operation.sId          = Graph.sOperationId;
		Operation.sDocumentId  = _sDocumentId;
		Operation.eSource      = eOperationSource;
		Operation.eSplitPolicy = eSplitPolicy;
		Operation.nCreatedAtUs = 20;
		REQUIRE(_Repositories.CreateCaptureOperation(Operation) == storage::E_REPO_RESULT::Ok);

		domain::S_EDIT_EVENT TransformationEvent;
		TransformationEvent.sEventId      = _sPrefix + "-transformation-event";
		TransformationEvent.sOperationId  = Graph.sOperationId;
		TransformationEvent.sDocumentId   = _sDocumentId;
		TransformationEvent.eEventType    = eEventType;
		TransformationEvent.eSource       = domain::E_EVENT_SOURCE::System;
		TransformationEvent.nOccurredAtUs = 20;
		TransformationEvent.sDetailsJson  = sDetails;
		REQUIRE(_Repositories.CreateEvent(TransformationEvent, &Graph.TransformationEvent)
			== storage::E_REPO_RESULT::Ok);
		REQUIRE(Graph.TransformationEvent.nEventSeq.has_value());

		for (const domain::S_CARD& Parent : Graph.Parents)
		{
			REQUIRE(_Repositories.UpdateCardDeletedState(
				Parent.sId, Parent.nPositionKey, std::int64_t{ 20 }, *Parent.sCurrentRevisionId)
				== storage::E_REPO_RESULT::Ok);
		}

		for (std::size_t i = 0; i < ChildBodies.size(); ++i)
		{
			const std::string  sIndex = std::to_string(i + 1);
			const std::int64_t nPosition = static_cast<std::int64_t>(i + 1) * 1024;

			domain::S_EDIT_EVENT Event;
			Event.sEventId      = _sPrefix + "-child-event-" + sIndex;
			Event.sOperationId  = Graph.sOperationId;
			Event.sDocumentId   = _sDocumentId;
			Event.sCardId       = ChildIds[i];
			Event.eEventType    = domain::E_EVENT_TYPE::Create;
			Event.eSource       = domain::E_EVENT_SOURCE::System;
			Event.nOccurredAtUs = 20;
			Event.sDetailsJson  = "{\"position_key\":" + std::to_string(nPosition)
				+ ",\"transformation_event_seq\":" + std::to_string(*Graph.TransformationEvent.nEventSeq)
				+ ",\"parent_card_ids\":" + detail::json_string_array(ParentIds) + "}";
			domain::S_EDIT_EVENT StoredEvent;
			REQUIRE(_Repositories.CreateEvent(Event, &StoredEvent) == storage::E_REPO_RESULT::Ok);
			REQUIRE(StoredEvent.nEventSeq.has_value());

			const std::int64_t nSequence = detail::issue_capture_sequence(_Database);
			const std::string  sRevisionId = _sPrefix + "-child-revision-" + sIndex;
			const std::string  sBodyHash = storage::TextHash(ChildBodies[i]);

			domain::S_CARD Card;
			Card.sId          = ChildIds[i];
			Card.sDocumentId  = _sDocumentId;
			Card.sOperationId = Graph.sOperationId;
			Card.nPositionKey = nPosition;
			Card.nCaptureSeq  = nSequence;
			Card.nCreatedAtUs = 20;
			Card.nUpdatedAtUs = 20;
			Card.eSource      = eCardSource;
			Card.sBody        = ChildBodies[i];
			Card.sBodyHash    = sBodyHash;
			REQUIRE(_Repositories.CreateCard(Card) == storage::E_REPO_RESULT::Ok);

			domain::S_CARD_REVISION Revision;
			Revision.sId          = sRevisionId;
			Revision.sCardId      = Card.sId;
			Revision.nEventSeq    = *StoredEvent.nEventSeq;
			Revision.sBody        = ChildBodies[i];
			Revision.sBodyHash    = sBodyHash;
			Revision.eSource      = eRevisionSource;
			Revision.nCreatedAtUs = 20;
			REQUIRE(_Repositories.CreateRevision(Revision) == storage::E_REPO_RESULT::Ok);
			REQUIRE(_Repositories.LinkInitialRevision(Card.sId, sRevisionId) == storage::E_REPO_RESULT::Ok);

			domain::S_CARD Stored = Card;
			Stored.sCurrentRevisionId = sRevisionId;
			Graph.Children.push_back(Stored);

			for (const domain::S_CARD& Parent : Graph.Parents)
			{
				domain::S_CARD_LINEAGE Lineage;
				Lineage.sParentCardId = Parent.sId;
				Lineage.sChildCardId  = Stored.sId;
				Lineage.nEventSeq     = *Graph.TransformationEvent.nEventSeq;
				Lineage.eRelationType = _eRelationType;
				REQUIRE(_Repositories.CreateLineage(Lineage) == storage::E_REPO_RESULT::Ok);
			}
		}

		REQUIRE(_Repositories.TouchDocument(_sDocumentId, 20) == storage::E_REPO_RESULT::Ok);
		REQUIRE(Transaction.Commit());

		for (domain::S_CARD& Parent : Graph.Parents) { Parent.nDeletedAtUs = 20; }
		return(Graph);
	}
}
