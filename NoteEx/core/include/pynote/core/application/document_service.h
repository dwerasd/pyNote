#pragma once

#include "pynote/core/domain/models.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pynote::core::storage { class C_DATABASE; class C_REPOSITORIES; }

// core 계층. 파이썬 원본 application/document_service.py 이식이다.
// 상태 전이와 목록 조회는 원본에서 UI 계층(ui/panels/document_navigator.py)에 있던 것을 옮겼다.

namespace pynote::core::application
{
	// NotFound 는 원본의 KeyError, Invalid 는 ValueError, Failed 는 저장 실패(sqlite3.Error)다.
	enum class E_DOCUMENT_RESULT { Ok, Invalid, Failed, NotFound };

	// 원본 DocumentView. 콤보 항목 순서(최근 문서, 보관함, 휴지통)와 같다.
	enum class E_DOCUMENT_VIEW { Active, Archived, Trashed };

	// 원본 DocumentSummary. 문자 수는 파이썬 len(str) 처럼 코드 포인트 수다.
	struct S_DOCUMENT_SUMMARY
	{
		domain::S_DOCUMENT Document;
		std::int64_t       nCardCount{ 0 };
		std::int64_t       nCharacterCount{ 0 };
	};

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

		// 원본 rename_document: 앞뒤 공백을 뗀 제목이 비면 Invalid 다. 같은 제목이어도 수정 시각은 갱신한다.
		E_DOCUMENT_RESULT RenameDocument(const std::string& _sDocumentId, const std::string& _sTitle,
			domain::S_DOCUMENT* _pOut);
		// 원본 archive_document/trash_document: 해당 시각과 수정 시각에 같은 시계 값을 넣는다.
		E_DOCUMENT_RESULT ArchiveDocument(const std::string& _sDocumentId, domain::S_DOCUMENT* _pOut);
		E_DOCUMENT_RESULT TrashDocument(const std::string& _sDocumentId, domain::S_DOCUMENT* _pOut);
		// 원본 restore_document: 휴지통 시각만 지운다(보관 상태는 남는다).
		E_DOCUMENT_RESULT RestoreDocument(const std::string& _sDocumentId, domain::S_DOCUMENT* _pOut);
		// 원본 unarchive_document.
		E_DOCUMENT_RESULT UnarchiveDocument(const std::string& _sDocumentId, domain::S_DOCUMENT* _pOut);

		// 원본 refresh 의 읽기 절반: 보기 필터, 제목의 casefold 부분 문자열 필터(질의는 앞뒤 공백 제거),
		// 삭제 카드를 뺀 집계, (수정 시각 내림차순, 생성 시각 내림차순, id) 정렬.
		E_DOCUMENT_RESULT ListSummaries(E_DOCUMENT_VIEW _eView, const std::string& _sQuery,
			std::vector<S_DOCUMENT_SUMMARY>* _pOut);

	private:
		E_DOCUMENT_RESULT require_document_(const std::string& _sDocumentId, domain::S_DOCUMENT* _pOut);
		E_DOCUMENT_RESULT store_document_(const domain::S_DOCUMENT& _Document, domain::S_DOCUMENT* _pOut);

		storage::C_DATABASE&     m_Database;
		storage::C_REPOSITORIES& m_Repositories;
		DocumentClock            m_Clock;
		DocumentIdFactory        m_IdFactory;
	};
}
