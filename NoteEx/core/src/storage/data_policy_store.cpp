#include "pynote/core/storage/data_policy_store.h"

#include "sqlite_statement_detail.h"

#include <cmath>

namespace pynote::core::storage
{
	namespace
	{
		// 유효하면 빈 문자열이다.
		std::string validation_error(const S_DATA_POLICY_UPDATE& _Update)
		{
			if (_Update.nDraftIdleMs < 0) { return(detail::as_sql(u8"draft 유휴 시간은 0 이상이어야 합니다.")); }
			if (_Update.sSplitPolicy != "keep" && _Update.sSplitPolicy != "split_by_blank_line")
			{
				return(detail::as_sql(u8"지원하지 않는 문단 분리 정책입니다: ") + _Update.sSplitPolicy);
			}
			if (_Update.nPreviewLines < 1) { return(detail::as_sql(u8"미리보기 줄 수는 1 이상이어야 합니다.")); }
			if (!(_Update.dBackupIntervalHours > 0.0) || !std::isfinite(_Update.dBackupIntervalHours))
			{
				return(detail::as_sql(u8"백업 주기는 0시간보다 커야 합니다."));
			}
			if (_Update.nTrashRetentionDays < 0)
			{
				return(detail::as_sql(u8"휴지통 보존 기간은 0일 이상이어야 합니다."));
			}
			return(std::string());
		}
	}

	bool SaveDataPolicy(
		C_DATABASE& _Database, const S_DATA_POLICY_UPDATE& _Update, std::int64_t _nUpdatedAtUs)
	{
		if (const std::string sError = validation_error(_Update); !sError.empty())
		{
			_Database.SetLastError(sError);
			return(false);
		}
		if (!_Database.IsOpen())
		{
			_Database.SetLastError(detail::as_sql(u8"데이터베이스가 열려 있지 않습니다."));
			return(false);
		}

		C_TRANSACTION Transaction(_Database);
		if (!Transaction.IsActive()) { return(false); }

		detail::C_STATEMENT Stmt(_Database.Handle(), u8R"SQL(
                    UPDATE data_policy_settings
                    SET draft_idle_ms = ?,
                        split_policy = ?,
                        preview_lines = ?,
                        backup_interval_hours = ?,
                        trash_retention_days = ?,
                        updated_at_us = ?
                    WHERE id = 1
                    )SQL");
		if (!Stmt.IsPrepared())
		{
			detail::report_failure(_Database);
			return(false);
		}
		Stmt.BindInt64(1, _Update.nDraftIdleMs);
		Stmt.BindText(2, _Update.sSplitPolicy);
		Stmt.BindInt64(3, _Update.nPreviewLines);
		const bool bReal =
			::sqlite3_bind_double(Stmt.Handle(), 4, _Update.dBackupIntervalHours) == SQLITE_OK;
		Stmt.BindInt64(5, _Update.nTrashRetentionDays);
		Stmt.BindInt64(6, _nUpdatedAtUs);
		if (!bReal || detail::run_done(_Database, Stmt) != E_REPO_RESULT::Ok) { return(false); }
		// 원본은 갱신 뒤 load() 가 행 부재를 RuntimeError 로 알린다.
		if (::sqlite3_changes(_Database.Handle()) != 1)
		{
			_Database.SetLastError(detail::as_sql(u8"data_policy_settings 단일 행이 없습니다."));
			return(false);
		}
		return(Transaction.Commit());
	}
}
