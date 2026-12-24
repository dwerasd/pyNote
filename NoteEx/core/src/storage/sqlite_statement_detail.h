#pragma once

#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"

#include <sqlite3/sqlite3.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// 저장 계층과 응용 서비스가 함께 쓰는 SQLite 문장 래퍼·열 접근·실패 보고다. core 내부 전용이다.

namespace pynote::core::storage::detail
{
	// u8 리터럴을 SQLite 가 받는 const char* 로 옮긴다. 이 기계에서 좁은 리터럴은 CP949 로
	// 컴파일되므로(spec_TR2 §1(a)) SQL 원문은 전건 u8 리터럴이고 형 변환은 여기 한 곳뿐이다.
	inline const char* as_sql(const char8_t* _pszSql)
	{
		return(reinterpret_cast<const char*>(_pszSql));
	}

	// ---------------------------------------------------------------------------------------
	// 준비된 문장 한 개. 소멸 시 finalize 한다.
	// ---------------------------------------------------------------------------------------
	class C_STATEMENT
	{
	public:
		C_STATEMENT(sqlite3* _pHandle, const char8_t* _pszSql)
		{
			if (_pHandle == nullptr) { return; }
			if (::sqlite3_prepare_v2(_pHandle, as_sql(_pszSql), -1, &m_pStmt, nullptr) != SQLITE_OK)
			{
				m_pStmt = nullptr;
			}
		}

		~C_STATEMENT()
		{
			if (m_pStmt != nullptr) { ::sqlite3_finalize(m_pStmt); }
		}

		C_STATEMENT(const C_STATEMENT&) = delete;
		C_STATEMENT& operator=(const C_STATEMENT&) = delete;

		bool IsPrepared() const noexcept { return(m_pStmt != nullptr); }
		bool BindOk() const noexcept { return(m_bBindOk); }
		sqlite3_stmt* Handle() const noexcept { return(m_pStmt); }

		void BindText(int _nIndex, std::string_view _sValue)
		{
			m_bBindOk = m_bBindOk && (::sqlite3_bind_text(
				m_pStmt, _nIndex, _sValue.data(), static_cast<int>(_sValue.size()), SQLITE_TRANSIENT) == SQLITE_OK);
		}

		void BindNullableText(int _nIndex, const std::optional<std::string>& _Value)
		{
			if (!_Value.has_value())
			{
				m_bBindOk = m_bBindOk && (::sqlite3_bind_null(m_pStmt, _nIndex) == SQLITE_OK);
				return;
			}
			this->BindText(_nIndex, *_Value);
		}

		void BindInt64(int _nIndex, std::int64_t _nValue)
		{
			m_bBindOk = m_bBindOk && (::sqlite3_bind_int64(m_pStmt, _nIndex, _nValue) == SQLITE_OK);
		}

		void BindNullableInt64(int _nIndex, const std::optional<std::int64_t>& _Value)
		{
			if (!_Value.has_value())
			{
				m_bBindOk = m_bBindOk && (::sqlite3_bind_null(m_pStmt, _nIndex) == SQLITE_OK);
				return;
			}
			this->BindInt64(_nIndex, *_Value);
		}

		int Step() { return(::sqlite3_step(m_pStmt)); }

	private:
		sqlite3_stmt* m_pStmt{ nullptr };
		bool          m_bBindOk{ true };
	};

	// ---------------------------------------------------------------------------------------
	// 열 접근. 원본이 sqlite3.Row 로 이름 접근을 하므로 이식도 이름으로 찾는다.
	// SELECT * 가 계약이라 열 위치를 코드에 박으면 스키마가 바뀔 때 조용히 어긋난다.
	// ---------------------------------------------------------------------------------------
	inline int column_index(sqlite3_stmt* _pStmt, const char* _pszName)
	{
		const int nCount = ::sqlite3_column_count(_pStmt);
		for (int i = 0; i < nCount; ++i)
		{
			const char* pszColumn = ::sqlite3_column_name(_pStmt, i);
			if (pszColumn != nullptr && std::string_view(pszColumn) == _pszName) { return(i); }
		}
		return(-1);
	}

	inline std::string column_text(sqlite3_stmt* _pStmt, const char* _pszName)
	{
		const int nIndex = column_index(_pStmt, _pszName);
		if (nIndex < 0) { return(std::string{}); }
		const unsigned char* pText = ::sqlite3_column_text(_pStmt, nIndex);
		const int            nSize = ::sqlite3_column_bytes(_pStmt, nIndex);
		if (pText == nullptr) { return(std::string{}); }
		return(std::string(reinterpret_cast<const char*>(pText), static_cast<std::size_t>(nSize)));
	}

	inline std::optional<std::string> column_nullable_text(sqlite3_stmt* _pStmt, const char* _pszName)
	{
		const int nIndex = column_index(_pStmt, _pszName);
		if (nIndex < 0 || ::sqlite3_column_type(_pStmt, nIndex) == SQLITE_NULL) { return(std::nullopt); }
		return(column_text(_pStmt, _pszName));
	}

	inline std::int64_t column_int64(sqlite3_stmt* _pStmt, const char* _pszName)
	{
		const int nIndex = column_index(_pStmt, _pszName);
		if (nIndex < 0) { return(0); }
		return(::sqlite3_column_int64(_pStmt, nIndex));
	}

	inline std::optional<std::int64_t> column_nullable_int64(sqlite3_stmt* _pStmt, const char* _pszName)
	{
		const int nIndex = column_index(_pStmt, _pszName);
		if (nIndex < 0 || ::sqlite3_column_type(_pStmt, nIndex) == SQLITE_NULL) { return(std::nullopt); }
		return(::sqlite3_column_int64(_pStmt, nIndex));
	}

	// 실패 사유를 연결의 LastError 에 옮긴다. C_DATABASE::Execute 가 sqlite3_exec 의 오류를
	// 두는 자리와 같아야 저장 계층의 보고가 어느 경로에서든 같은 모양이 된다.
	inline E_REPO_RESULT report_failure(C_DATABASE& _database)
	{
		if (!_database.IsOpen()) { _database.SetLastError("연결이 열려 있지 않습니다."); }
		else { _database.SetLastError(::sqlite3_errmsg(_database.Handle())); }
		return(E_REPO_RESULT::Failed);
	}

	// 행을 돌려주지 않는 문장의 공통 실행 경로.
	inline E_REPO_RESULT run_done(C_DATABASE& _database, C_STATEMENT& _Stmt)
	{
		if (!_Stmt.BindOk()) { return(report_failure(_database)); }
		if (_Stmt.Step() != SQLITE_DONE) { return(report_failure(_database)); }
		return(E_REPO_RESULT::Ok);
	}
}
