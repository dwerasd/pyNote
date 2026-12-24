#include "pynote/core/application/purge_service.h"

#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/core/text/json_value.h"
#include "../storage/sqlite_statement_detail.h"

#include <initializer_list>
#include <limits>
#include <set>
#include <string_view>
#include <utility>

namespace pynote::core::application
{
	namespace
	{
		using storage::detail::C_STATEMENT;
		using storage::detail::column_int64;
		using storage::detail::column_nullable_text;
		using storage::detail::column_text;
		using storage::detail::report_failure;
		using storage::detail::run_done;

		constexpr std::int64_t MICROSECONDS_PER_DAY = 24LL * 60 * 60 * 1'000'000;

		E_PURGE_RESULT from_repo(storage::E_REPO_RESULT _eResult)
		{
			switch (_eResult) {
			case storage::E_REPO_RESULT::Ok: return E_PURGE_RESULT::Ok;
			case storage::E_REPO_RESULT::NotFound: return E_PURGE_RESULT::NotFound;
			case storage::E_REPO_RESULT::Invalid: return E_PURGE_RESULT::Invalid;
			default: return E_PURGE_RESULT::Failed;
			}
		}

		E_PURGE_RESULT sql_failed(storage::C_DATABASE& _Database)
		{
			return from_repo(report_failure(_Database));
		}

		// 문자열 인자만 받는 쓰기 문장 하나를 실행한다.
		E_PURGE_RESULT run_bound(storage::C_DATABASE& _Database, const char8_t* _pszSql,
			std::initializer_list<std::string_view> _Params)
		{
			C_STATEMENT Stmt(_Database.Handle(), _pszSql);
			if (!Stmt.IsPrepared()) { return sql_failed(_Database); }
			int index = 1;
			for (const std::string_view param : _Params) { Stmt.BindText(index++, param); }
			return from_repo(run_done(_Database, Stmt));
		}

		std::u8string placeholders(std::size_t _nCount)
		{
			std::u8string sResult;
			for (std::size_t i = 0; i < _nCount; ++i) { sResult += (i == 0) ? u8"?" : u8",?"; }
			return sResult;
		}

		// 원본 _scrub_json 이다. 키는 그대로 두고 문자열 값만 비밀 순서대로 하나씩 전체 치환한다.
		void scrub_json(text::S_JSON_VALUE* _pValue, const std::vector<std::string>& _Secrets)
		{
			for (text::S_JSON_VALUE& item : _pValue->Items) { scrub_json(&item, _Secrets); }
			for (auto& member : _pValue->Members) { scrub_json(&member.second, _Secrets); }
			if (_pValue->eKind != text::E_JSON_KIND::String) { return; }

			const std::string_view marker(reinterpret_cast<const char*>(PURGE_REDACTED_MARKER));
			for (const std::string& secret : _Secrets) {
				if (secret.empty()) { continue; }
				for (std::size_t pos = _pValue->sText.find(secret); pos != std::string::npos;
					pos = _pValue->sText.find(secret, pos + marker.size())) {
					_pValue->sText.replace(pos, secret.size(), marker);
				}
			}
		}
	}

	C_PURGE_SERVICE::C_PURGE_SERVICE(storage::C_DATABASE& _Database,
		storage::C_REPOSITORIES& _Repositories, PurgeClock _Clock)
		: m_Database(_Database), m_Repositories(_Repositories), m_Clock(std::move(_Clock))
	{
	}

	E_PURGE_RESULT C_PURGE_SERVICE::require_expired_(const std::optional<std::int64_t>& _nDeletedAtUs,
		std::int64_t _nRetentionDays, const char* _pszLabel)
	{
		if (_nRetentionDays < 0) {
			m_Database.SetLastError("휴지통 보존 기간은 0일 이상이어야 합니다.");
			return E_PURGE_RESULT::Invalid;
		}
		if (!_nDeletedAtUs.has_value()) {
			m_Database.SetLastError(std::string("휴지통에 있는 ") + _pszLabel + "만 purge할 수 있습니다.");
			return E_PURGE_RESULT::Invalid;
		}
		const std::int64_t now = m_Clock();
		// 원본은 임의 정밀도 정수다. 곱·뺄셈이 int64 를 벗어나면 기준 시각이 모든 삭제 시각보다 이르다.
		bool expired = false;
		if (_nRetentionDays <= (std::numeric_limits<std::int64_t>::max)() / MICROSECONDS_PER_DAY) {
			const std::int64_t retention = _nRetentionDays * MICROSECONDS_PER_DAY;
			expired = now >= (std::numeric_limits<std::int64_t>::min)() + retention
				&& *_nDeletedAtUs <= now - retention;
		}
		if (!expired) {
			m_Database.SetLastError(std::string("휴지통 보존 기간이 지나지 않은 ") + _pszLabel + "입니다.");
			return E_PURGE_RESULT::Invalid;
		}
		return E_PURGE_RESULT::Ok;
	}

	E_PURGE_RESULT C_PURGE_SERVICE::fail_nested_()
	{
		if (m_Database.IsOpen() && ::sqlite3_get_autocommit(m_Database.Handle()) == 0) {
			m_Database.SetLastError("중첩 트랜잭션은 지원하지 않습니다.");
		}
		return E_PURGE_RESULT::Failed;
	}

	E_PURGE_RESULT C_PURGE_SERVICE::PurgeCard(const std::string& _sCardId,
		std::int64_t _nRetentionDays, S_PURGE_RESULT* _pOut)
	{
		domain::S_CARD Card;
		const auto cardResult = m_Repositories.GetCard(_sCardId, &Card);
		if (cardResult == storage::E_REPO_RESULT::NotFound) {
			m_Database.SetLastError("존재하지 않는 카드입니다: " + _sCardId);
			return E_PURGE_RESULT::NotFound;
		}
		if (cardResult != storage::E_REPO_RESULT::Ok) { return from_repo(cardResult); }
		auto result = this->require_expired_(Card.nDeletedAtUs, _nRetentionDays, "카드");
		if (result != E_PURGE_RESULT::Ok) { return result; }
		const std::int64_t now = m_Clock();

		std::vector<std::string> RevisionIds;
		{
			C_STATEMENT Stmt(m_Database.Handle(), u8R"SQL(SELECT id FROM card_revisions WHERE card_id = ?)SQL");
			if (!Stmt.IsPrepared()) { return sql_failed(m_Database); }
			Stmt.BindText(1, _sCardId);
			if (!Stmt.BindOk()) { return sql_failed(m_Database); }
			int step = 0;
			while ((step = Stmt.Step()) == SQLITE_ROW) { RevisionIds.push_back(column_text(Stmt.Handle(), "id")); }
			if (step != SQLITE_DONE) { return sql_failed(m_Database); }
		}
		std::set<std::int64_t> SharedSet;
		{
			C_STATEMENT Stmt(m_Database.Handle(), u8R"SQL(
            SELECT event_seq, parent_card_id, child_card_id
            FROM card_lineage
            WHERE parent_card_id = ? OR child_card_id = ?
            )SQL");
			if (!Stmt.IsPrepared()) { return sql_failed(m_Database); }
			Stmt.BindText(1, _sCardId);
			Stmt.BindText(2, _sCardId);
			if (!Stmt.BindOk()) { return sql_failed(m_Database); }
			int step = 0;
			while ((step = Stmt.Step()) == SQLITE_ROW) {
				if (column_text(Stmt.Handle(), "parent_card_id") != _sCardId
					|| column_text(Stmt.Handle(), "child_card_id") != _sCardId) {
					SharedSet.insert(column_int64(Stmt.Handle(), "event_seq"));
				}
			}
			if (step != SQLITE_DONE) { return sql_failed(m_Database); }
		}
		const std::vector<std::int64_t> SharedSeqs(SharedSet.begin(), SharedSet.end());

		storage::C_TRANSACTION Transaction(m_Database);
		if (!Transaction.IsActive()) { return this->fail_nested_(); }

		// 카드↔리비전 상호 참조를 먼저 끊어야 FK 제약을 어기지 않는다.
		result = run_bound(m_Database, u8R"SQL(UPDATE cards SET current_revision_id = NULL WHERE id = ?)SQL", { _sCardId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = run_bound(m_Database, u8R"SQL(DELETE FROM drafts WHERE card_id = ?)SQL", { _sCardId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = run_bound(m_Database, u8R"SQL(DELETE FROM card_file_bindings WHERE card_id = ?)SQL", { _sCardId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = run_bound(m_Database, u8R"SQL(
                    DELETE FROM card_lineage
                    WHERE parent_card_id = ? OR child_card_id = ?
                    )SQL", { _sCardId, _sCardId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = this->clear_card_ui_references_(_sCardId, RevisionIds, now);
		if (result != E_PURGE_RESULT::Ok) { return result; }
		// parent_revision_id 는 같은 표를 RESTRICT 로 참조하므로 체인을 먼저 끊는다.
		result = run_bound(m_Database, u8R"SQL(UPDATE card_revisions SET parent_revision_id = NULL WHERE card_id = ?)SQL", { _sCardId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = run_bound(m_Database, u8R"SQL(DELETE FROM card_revisions WHERE card_id = ?)SQL", { _sCardId });
		if (result != E_PURGE_RESULT::Ok) { return result; }

		std::vector<std::string> Secrets{ _sCardId, Card.sBody };
		Secrets.insert(Secrets.end(), RevisionIds.begin(), RevisionIds.end());
		std::int64_t redactedEvents = 0;
		result = this->redact_shared_events_(SharedSeqs, _sCardId, Secrets, now, &redactedEvents);
		if (result != E_PURGE_RESULT::Ok) { return result; }
		if (!SharedSeqs.empty()) {
			const std::u8string sql = u8"\n                        DELETE FROM edit_events\n"
				u8"                        WHERE card_id = ? AND event_seq NOT IN ("
				+ placeholders(SharedSeqs.size()) + u8")\n                        ";
			C_STATEMENT Stmt(m_Database.Handle(), sql.c_str());
			if (!Stmt.IsPrepared()) { return sql_failed(m_Database); }
			Stmt.BindText(1, _sCardId);
			int index = 2;
			for (const std::int64_t seq : SharedSeqs) { Stmt.BindInt64(index++, seq); }
			result = from_repo(run_done(m_Database, Stmt));
		}
		else {
			result = run_bound(m_Database, u8R"SQL(DELETE FROM edit_events WHERE card_id = ?)SQL", { _sCardId });
		}
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = run_bound(m_Database, u8R"SQL(DELETE FROM cards WHERE id = ?)SQL", { _sCardId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		std::int64_t redactedOperations = 0;
		result = this->redact_operation_(Card.sOperationId, now, &redactedOperations);
		if (result != E_PURGE_RESULT::Ok) { return result; }
		if (!Transaction.Commit()) { return E_PURGE_RESULT::Failed; }

		*_pOut = S_PURGE_RESULT{ _sCardId, E_PURGE_TARGET_KIND::Card, 1, redactedEvents, redactedOperations };
		return E_PURGE_RESULT::Ok;
	}

	E_PURGE_RESULT C_PURGE_SERVICE::PurgeDocument(const std::string& _sDocumentId,
		std::int64_t _nRetentionDays, S_PURGE_RESULT* _pOut)
	{
		domain::S_DOCUMENT Document;
		const auto documentResult = m_Repositories.GetDocument(_sDocumentId, &Document);
		if (documentResult == storage::E_REPO_RESULT::NotFound) {
			m_Database.SetLastError("존재하지 않는 문서입니다: " + _sDocumentId);
			return E_PURGE_RESULT::NotFound;
		}
		if (documentResult != storage::E_REPO_RESULT::Ok) { return from_repo(documentResult); }
		auto result = this->require_expired_(Document.nTrashedAtUs, _nRetentionDays, "문서");
		if (result != E_PURGE_RESULT::Ok) { return result; }

		std::vector<std::string> CardIds;
		{
			C_STATEMENT Stmt(m_Database.Handle(), u8R"SQL(SELECT id FROM cards WHERE document_id = ?)SQL");
			if (!Stmt.IsPrepared()) { return sql_failed(m_Database); }
			Stmt.BindText(1, _sDocumentId);
			if (!Stmt.BindOk()) { return sql_failed(m_Database); }
			int step = 0;
			while ((step = Stmt.Step()) == SQLITE_ROW) { CardIds.push_back(column_text(Stmt.Handle(), "id")); }
			if (step != SQLITE_DONE) { return sql_failed(m_Database); }
		}

		storage::C_TRANSACTION Transaction(m_Database);
		if (!Transaction.IsActive()) { return this->fail_nested_(); }

		result = run_bound(m_Database, u8R"SQL(
                    UPDATE cards
                    SET current_revision_id = NULL
                    WHERE document_id = ?
                    )SQL", { _sDocumentId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = run_bound(m_Database, u8R"SQL(DELETE FROM drafts WHERE document_id = ?)SQL", { _sDocumentId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = run_bound(m_Database, u8R"SQL(
                    DELETE FROM card_file_bindings
                    WHERE card_id IN (
                        SELECT id FROM cards WHERE document_id = ?
                    )
                    )SQL", { _sDocumentId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		if (!CardIds.empty()) {
			const std::u8string list = placeholders(CardIds.size());
			const std::u8string sql = u8"\n                        DELETE FROM card_lineage\n"
				u8"                        WHERE parent_card_id IN (" + list + u8")\n"
				u8"                           OR child_card_id IN (" + list + u8")\n                        ";
			C_STATEMENT Stmt(m_Database.Handle(), sql.c_str());
			if (!Stmt.IsPrepared()) { return sql_failed(m_Database); }
			int index = 1;
			for (int repeat = 0; repeat < 2; ++repeat) {
				for (const std::string& cardId : CardIds) { Stmt.BindText(index++, cardId); }
			}
			result = from_repo(run_done(m_Database, Stmt));
			if (result != E_PURGE_RESULT::Ok) { return result; }
		}
		// 실제 행 삭제는 뒤에서 하고 여기서는 리비전 FK 만 먼저 푼다.
		{
			const std::int64_t updatedAt = m_Clock();
			C_STATEMENT Stmt(m_Database.Handle(), u8R"SQL(
                    UPDATE document_ui_states
                    SET selected_card_id = NULL,
                        editor_card_id = NULL,
                        editor_base_revision_id = NULL,
                        updated_at_us = ?
                    WHERE document_id = ?
                    )SQL");
			if (!Stmt.IsPrepared()) { return sql_failed(m_Database); }
			Stmt.BindInt64(1, updatedAt);
			Stmt.BindText(2, _sDocumentId);
			result = from_repo(run_done(m_Database, Stmt));
			if (result != E_PURGE_RESULT::Ok) { return result; }
		}
		result = run_bound(m_Database, u8R"SQL(
                    UPDATE card_revisions
                    SET parent_revision_id = NULL
                    WHERE card_id IN (
                        SELECT id FROM cards WHERE document_id = ?
                    )
                    )SQL", { _sDocumentId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = run_bound(m_Database, u8R"SQL(
                    DELETE FROM card_revisions
                    WHERE card_id IN (
                        SELECT id FROM cards WHERE document_id = ?
                    )
                    )SQL", { _sDocumentId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = run_bound(m_Database, u8R"SQL(DELETE FROM edit_events WHERE document_id = ?)SQL", { _sDocumentId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = run_bound(m_Database, u8R"SQL(DELETE FROM cards WHERE document_id = ?)SQL", { _sDocumentId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = run_bound(m_Database, u8R"SQL(DELETE FROM capture_operations WHERE document_id = ?)SQL", { _sDocumentId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = run_bound(m_Database, u8R"SQL(DELETE FROM document_ui_states WHERE document_id = ?)SQL", { _sDocumentId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = this->remove_document_from_workspace_(_sDocumentId);
		if (result != E_PURGE_RESULT::Ok) { return result; }
		result = run_bound(m_Database, u8R"SQL(DELETE FROM documents WHERE id = ?)SQL", { _sDocumentId });
		if (result != E_PURGE_RESULT::Ok) { return result; }
		if (!Transaction.Commit()) { return E_PURGE_RESULT::Failed; }

		*_pOut = S_PURGE_RESULT{ _sDocumentId, E_PURGE_TARGET_KIND::Document,
			static_cast<std::int64_t>(CardIds.size()), 0, 0 };
		return E_PURGE_RESULT::Ok;
	}

	E_PURGE_RESULT C_PURGE_SERVICE::clear_card_ui_references_(const std::string& _sCardId,
		const std::vector<std::string>& _RevisionIds, std::int64_t _nUpdatedAtUs)
	{
		{
			C_STATEMENT Stmt(m_Database.Handle(), u8R"SQL(
            UPDATE document_ui_states
            SET selected_card_id = CASE
                    WHEN selected_card_id = ? THEN NULL ELSE selected_card_id END,
                editor_card_id = CASE
                    WHEN editor_card_id = ? THEN NULL ELSE editor_card_id END,
                updated_at_us = ?
            WHERE selected_card_id = ? OR editor_card_id = ?
            )SQL");
			if (!Stmt.IsPrepared()) { return sql_failed(m_Database); }
			Stmt.BindText(1, _sCardId);
			Stmt.BindText(2, _sCardId);
			Stmt.BindInt64(3, _nUpdatedAtUs);
			Stmt.BindText(4, _sCardId);
			Stmt.BindText(5, _sCardId);
			const auto result = from_repo(run_done(m_Database, Stmt));
			if (result != E_PURGE_RESULT::Ok) { return result; }
		}
		if (_RevisionIds.empty()) { return E_PURGE_RESULT::Ok; }
		const std::u8string sql = u8"\n                UPDATE document_ui_states\n"
			u8"                SET editor_base_revision_id = NULL, updated_at_us = ?\n"
			u8"                WHERE editor_base_revision_id IN ("
			+ placeholders(_RevisionIds.size()) + u8")\n                ";
		C_STATEMENT Stmt(m_Database.Handle(), sql.c_str());
		if (!Stmt.IsPrepared()) { return sql_failed(m_Database); }
		Stmt.BindInt64(1, _nUpdatedAtUs);
		int index = 2;
		for (const std::string& revisionId : _RevisionIds) { Stmt.BindText(index++, revisionId); }
		return from_repo(run_done(m_Database, Stmt));
	}

	E_PURGE_RESULT C_PURGE_SERVICE::redact_shared_events_(const std::vector<std::int64_t>& _EventSeqs,
		const std::string& _sCardId, const std::vector<std::string>& _Secrets,
		std::int64_t _nRedactedAtUs, std::int64_t* _pRedacted)
	{
		for (const std::int64_t seq : _EventSeqs) {
			std::string detailsJson;
			{
				C_STATEMENT Stmt(m_Database.Handle(), u8R"SQL(
                SELECT card_id, details_json
                FROM edit_events
                WHERE event_seq = ?
                )SQL");
				if (!Stmt.IsPrepared()) { return sql_failed(m_Database); }
				Stmt.BindInt64(1, seq);
				if (!Stmt.BindOk()) { return sql_failed(m_Database); }
				const int step = Stmt.Step();
				if (step == SQLITE_DONE) { continue; }
				if (step != SQLITE_ROW) { return sql_failed(m_Database); }
				detailsJson = column_text(Stmt.Handle(), "details_json");
			}
			text::S_JSON_VALUE Details;
			if (!text::JsonParse(detailsJson, &Details)) {
				m_Database.SetLastError("JSON 해석에 실패했습니다: edit_events.details_json");
				return E_PURGE_RESULT::Invalid;
			}
			scrub_json(&Details, _Secrets);
			if (Details.eKind != text::E_JSON_KIND::Object) {
				text::S_JSON_VALUE Wrapped;
				Wrapped.eKind = text::E_JSON_KIND::Object;
				Wrapped.Set("details", std::move(Details));
				Details = std::move(Wrapped);
			}
			Details.Set("purge_redacted", text::JsonBool(true));
			Details.Set("redacted_at_us", text::JsonInteger(_nRedactedAtUs));
			const std::string redacted = text::JsonDump(Details, text::E_JSON_STYLE::Compact);

			C_STATEMENT Stmt(m_Database.Handle(), u8R"SQL(
                UPDATE edit_events
                SET card_id = CASE WHEN card_id = ? THEN NULL ELSE card_id END,
                    details_json = ?
                WHERE event_seq = ?
                )SQL");
			if (!Stmt.IsPrepared()) { return sql_failed(m_Database); }
			Stmt.BindText(1, _sCardId);
			Stmt.BindText(2, redacted);
			Stmt.BindInt64(3, seq);
			const auto result = from_repo(run_done(m_Database, Stmt));
			if (result != E_PURGE_RESULT::Ok) { return result; }
			++*_pRedacted;
		}
		return E_PURGE_RESULT::Ok;
	}

	E_PURGE_RESULT C_PURGE_SERVICE::redact_operation_(const std::string& _sOperationId,
		std::int64_t _nRedactedAtUs, std::int64_t* _pRedacted)
	{
		*_pRedacted = 0;
		{
			C_STATEMENT Stmt(m_Database.Handle(), u8R"SQL(
            SELECT original_text
            FROM capture_operations
            WHERE id = ?
            )SQL");
			if (!Stmt.IsPrepared()) { return sql_failed(m_Database); }
			Stmt.BindText(1, _sOperationId);
			if (!Stmt.BindOk()) { return sql_failed(m_Database); }
			const int step = Stmt.Step();
			if (step == SQLITE_DONE) { return E_PURGE_RESULT::Ok; }
			if (step != SQLITE_ROW) { return sql_failed(m_Database); }
			if (!column_nullable_text(Stmt.Handle(), "original_text").has_value()) { return E_PURGE_RESULT::Ok; }
		}
		C_STATEMENT Stmt(m_Database.Handle(), u8R"SQL(
            UPDATE capture_operations
            SET original_text = NULL,
                original_hash = NULL,
                original_redacted_at_us = ?
            WHERE id = ?
            )SQL");
		if (!Stmt.IsPrepared()) { return sql_failed(m_Database); }
		Stmt.BindInt64(1, _nRedactedAtUs);
		Stmt.BindText(2, _sOperationId);
		const auto result = from_repo(run_done(m_Database, Stmt));
		if (result == E_PURGE_RESULT::Ok) { *_pRedacted = 1; }
		return result;
	}

	E_PURGE_RESULT C_PURGE_SERVICE::remove_document_from_workspace_(const std::string& _sDocumentId)
	{
		struct S_WINDOW_ROW
		{
			std::string                sWindowId;
			std::string                sOpenDocumentIdsJson;
			std::optional<std::string> sActiveDocumentId;
		};
		std::vector<S_WINDOW_ROW> Rows;
		{
			C_STATEMENT Stmt(m_Database.Handle(), u8R"SQL(
            SELECT window_id, open_document_ids_json, active_document_id
            FROM workspace_windows
            )SQL");
			if (!Stmt.IsPrepared()) { return sql_failed(m_Database); }
			int step = 0;
			while ((step = Stmt.Step()) == SQLITE_ROW) {
				Rows.push_back({ column_text(Stmt.Handle(), "window_id"),
					column_text(Stmt.Handle(), "open_document_ids_json"),
					column_nullable_text(Stmt.Handle(), "active_document_id") });
			}
			if (step != SQLITE_DONE) { return sql_failed(m_Database); }
		}

		for (const S_WINDOW_ROW& row : Rows) {
			text::S_JSON_VALUE Decoded;
			if (!text::JsonParse(row.sOpenDocumentIdsJson, &Decoded)) {
				m_Database.SetLastError("JSON 해석에 실패했습니다: workspace_windows.open_document_ids_json");
				return E_PURGE_RESULT::Invalid;
			}
			bool valid = Decoded.eKind == text::E_JSON_KIND::Array;
			std::set<std::string> Unique;
			for (const text::S_JSON_VALUE& item : Decoded.Items) {
				valid = valid && item.eKind == text::E_JSON_KIND::String && Unique.insert(item.sText).second;
			}
			if (!valid) {
				m_Database.SetLastError("workspace_windows의 열린 문서 목록 형식이 잘못되었습니다.");
				return E_PURGE_RESULT::Invalid;
			}
			if (row.sActiveDocumentId.has_value() && !Unique.contains(*row.sActiveDocumentId)) {
				m_Database.SetLastError("workspace_windows의 활성 문서가 열린 탭에 없습니다.");
				return E_PURGE_RESULT::Invalid;
			}
			text::S_JSON_VALUE Remaining;
			Remaining.eKind = text::E_JSON_KIND::Array;
			for (text::S_JSON_VALUE& item : Decoded.Items) {
				if (item.sText != _sDocumentId) { Remaining.Items.push_back(std::move(item)); }
			}
			const std::string encoded = text::JsonDump(Remaining, text::E_JSON_STYLE::Compact);
			const std::optional<std::string> active =
				row.sActiveDocumentId == std::optional<std::string>(_sDocumentId) ? std::nullopt : row.sActiveDocumentId;
			const std::int64_t updatedAt = m_Clock();

			C_STATEMENT Stmt(m_Database.Handle(), u8R"SQL(
                UPDATE workspace_windows
                SET open_document_ids_json = ?,
                    active_document_id = ?,
                    updated_at_us = ?
                WHERE window_id = ?
                )SQL");
			if (!Stmt.IsPrepared()) { return sql_failed(m_Database); }
			Stmt.BindText(1, encoded);
			Stmt.BindNullableText(2, active);
			Stmt.BindInt64(3, updatedAt);
			Stmt.BindText(4, row.sWindowId);
			const auto result = from_repo(run_done(m_Database, Stmt));
			if (result != E_PURGE_RESULT::Ok) { return result; }
		}
		return E_PURGE_RESULT::Ok;
	}
}
