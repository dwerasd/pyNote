#include "pynote/core/application/document_service.h"

#include "pynote/core/application/search_result_plan.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "../text/python_text_detail.h"

#include <algorithm>
#include <set>
#include <utility>
#include <vector>

namespace pynote::core::application
{
	namespace
	{
		std::string u8_text(const char8_t* _pszText) { return std::string(reinterpret_cast<const char*>(_pszText)); }

		E_DOCUMENT_RESULT from_repo(storage::E_REPO_RESULT _eResult)
		{
			switch (_eResult) {
			case storage::E_REPO_RESULT::Ok: return E_DOCUMENT_RESULT::Ok;
			case storage::E_REPO_RESULT::NotFound: return E_DOCUMENT_RESULT::NotFound;
			case storage::E_REPO_RESULT::Invalid: return E_DOCUMENT_RESULT::Invalid;
			default: return E_DOCUMENT_RESULT::Failed;
			}
		}

		std::int64_t count_codepoints(const std::string& _sText)
		{
			std::int64_t nCount = 0;
			for (const char ch : _sText) {
				if ((static_cast<unsigned char>(ch) & 0xc0u) != 0x80u) { ++nCount; }
			}
			return nCount;
		}

		bool matches_view(const domain::S_DOCUMENT& _Document, E_DOCUMENT_VIEW _eView)
		{
			if (_eView == E_DOCUMENT_VIEW::Trashed) { return _Document.nTrashedAtUs.has_value(); }
			if (_Document.nTrashedAtUs.has_value()) { return false; }
			if (_eView == E_DOCUMENT_VIEW::Archived) { return _Document.nArchivedAtUs.has_value(); }
			return !_Document.nArchivedAtUs.has_value();
		}

		// 원본 `not query or query in title.casefold()` 다. casefold 표는 검색 계획기 안에만 있으므로
		// 후보를 문서 포트로, 빈 결과를 카드 포트로 넣어 제목 일치 행만 받는다(표를 두 벌 두지 않는다).
		bool filter_by_title(std::vector<domain::S_DOCUMENT>* _pDocuments, const std::string& _sQuery)
		{
			const std::vector<domain::S_DOCUMENT> Candidates = *_pDocuments;
			const C_SEARCH_RESULT_PLANNER Planner(
				[&Candidates](const std::string&, std::vector<domain::S_DOCUMENT>* _pOut) {
					*_pOut = Candidates;
					return storage::E_REPO_RESULT::Ok;
				},
				[](const std::string&, std::vector<domain::S_CARD>*) { return storage::E_REPO_RESULT::Ok; },
				[](const std::string&, domain::S_DOCUMENT*) { return storage::E_REPO_RESULT::NotFound; });
			const S_SEARCH_RESULT_PLAN Plan = Planner.Plan(_sQuery);
			if (!Plan.Succeeded()) { return false; }
			if (Plan.eState == E_SEARCH_RESULT_STATE::NeedsQuery) { return true; }
			std::set<std::string> Matched;
			for (const S_SEARCH_RESULT_ROW& row : Plan.Rows) { Matched.insert(row.sDocumentId); }
			std::erase_if(*_pDocuments,
				[&Matched](const domain::S_DOCUMENT& _Document) { return !Matched.contains(_Document.sId); });
			return true;
		}
	}

	C_DOCUMENT_SERVICE::C_DOCUMENT_SERVICE(storage::C_DATABASE& _Database,
		storage::C_REPOSITORIES& _Repositories, DocumentClock _Clock, DocumentIdFactory _IdFactory)
		: m_Database(_Database), m_Repositories(_Repositories),
		  m_Clock(std::move(_Clock)), m_IdFactory(std::move(_IdFactory))
	{
	}

	E_DOCUMENT_RESULT C_DOCUMENT_SERVICE::NextDefaultTitle(std::string* _pOut)
	{
		std::vector<domain::S_DOCUMENT> Documents;
		const auto result = m_Repositories.ListDocuments(&Documents);
		if (result != storage::E_REPO_RESULT::Ok) {
			return result == storage::E_REPO_RESULT::Invalid ? E_DOCUMENT_RESULT::Invalid : E_DOCUMENT_RESULT::Failed;
		}
		std::set<std::string> Titles;
		for (const domain::S_DOCUMENT& document : Documents) { Titles.insert(document.sTitle); }

		const std::string base = u8_text(u8"새 문서");
		std::string title = base;
		for (std::int64_t suffix = 2; Titles.contains(title); ++suffix) {
			title = base + " " + std::to_string(suffix);
		}
		*_pOut = std::move(title);
		return E_DOCUMENT_RESULT::Ok;
	}

	E_DOCUMENT_RESULT C_DOCUMENT_SERVICE::CreateDocument(const std::optional<std::string>& _sTitle,
		domain::S_DOCUMENT* _pOut)
	{
		std::string title;
		if (_sTitle.has_value()) { title = text::detail::python_strip(*_sTitle); }
		else {
			const auto result = this->NextDefaultTitle(&title);
			if (result != E_DOCUMENT_RESULT::Ok) { return result; }
		}
		if (title.empty()) {
			m_Database.SetLastError("문서 제목은 비어 있을 수 없습니다.");
			return E_DOCUMENT_RESULT::Invalid;
		}
		const std::int64_t now = m_Clock();
		domain::S_DOCUMENT Document;
		Document.sId = m_IdFactory();
		Document.sTitle = std::move(title);
		Document.nCreatedAtUs = now;
		Document.nUpdatedAtUs = now;
		if (m_Repositories.CreateDocument(Document) != storage::E_REPO_RESULT::Ok) { return E_DOCUMENT_RESULT::Failed; }
		*_pOut = std::move(Document);
		return E_DOCUMENT_RESULT::Ok;
	}

	E_DOCUMENT_RESULT C_DOCUMENT_SERVICE::require_document_(const std::string& _sDocumentId,
		domain::S_DOCUMENT* _pOut)
	{
		const auto result = m_Repositories.GetDocument(_sDocumentId, _pOut);
		if (result == storage::E_REPO_RESULT::NotFound) {
			m_Database.SetLastError(u8_text(u8"존재하지 않는 문서입니다: ") + _sDocumentId);
		}
		return from_repo(result);
	}

	E_DOCUMENT_RESULT C_DOCUMENT_SERVICE::store_document_(const domain::S_DOCUMENT& _Document,
		domain::S_DOCUMENT* _pOut)
	{
		const auto result = m_Repositories.UpdateDocument(_Document);
		if (result != storage::E_REPO_RESULT::Ok) { return from_repo(result); }
		*_pOut = _Document;
		return E_DOCUMENT_RESULT::Ok;
	}

	E_DOCUMENT_RESULT C_DOCUMENT_SERVICE::RenameDocument(const std::string& _sDocumentId,
		const std::string& _sTitle, domain::S_DOCUMENT* _pOut)
	{
		std::string title = text::detail::python_strip(_sTitle);
		if (title.empty()) {
			m_Database.SetLastError(u8_text(u8"문서 제목은 비어 있을 수 없습니다."));
			return E_DOCUMENT_RESULT::Invalid;
		}
		domain::S_DOCUMENT Document;
		const auto result = this->require_document_(_sDocumentId, &Document);
		if (result != E_DOCUMENT_RESULT::Ok) { return result; }
		Document.sTitle = std::move(title);
		Document.nUpdatedAtUs = m_Clock();
		return this->store_document_(Document, _pOut);
	}

	E_DOCUMENT_RESULT C_DOCUMENT_SERVICE::ArchiveDocument(const std::string& _sDocumentId,
		domain::S_DOCUMENT* _pOut)
	{
		domain::S_DOCUMENT Document;
		const auto result = this->require_document_(_sDocumentId, &Document);
		if (result != E_DOCUMENT_RESULT::Ok) { return result; }
		const std::int64_t now = m_Clock();
		Document.nArchivedAtUs = now;
		Document.nUpdatedAtUs = now;
		return this->store_document_(Document, _pOut);
	}

	E_DOCUMENT_RESULT C_DOCUMENT_SERVICE::TrashDocument(const std::string& _sDocumentId,
		domain::S_DOCUMENT* _pOut)
	{
		domain::S_DOCUMENT Document;
		const auto result = this->require_document_(_sDocumentId, &Document);
		if (result != E_DOCUMENT_RESULT::Ok) { return result; }
		const std::int64_t now = m_Clock();
		Document.nTrashedAtUs = now;
		Document.nUpdatedAtUs = now;
		return this->store_document_(Document, _pOut);
	}

	E_DOCUMENT_RESULT C_DOCUMENT_SERVICE::RestoreDocument(const std::string& _sDocumentId,
		domain::S_DOCUMENT* _pOut)
	{
		domain::S_DOCUMENT Document;
		const auto result = this->require_document_(_sDocumentId, &Document);
		if (result != E_DOCUMENT_RESULT::Ok) { return result; }
		Document.nTrashedAtUs.reset();
		Document.nUpdatedAtUs = m_Clock();
		return this->store_document_(Document, _pOut);
	}

	E_DOCUMENT_RESULT C_DOCUMENT_SERVICE::UnarchiveDocument(const std::string& _sDocumentId,
		domain::S_DOCUMENT* _pOut)
	{
		domain::S_DOCUMENT Document;
		const auto result = this->require_document_(_sDocumentId, &Document);
		if (result != E_DOCUMENT_RESULT::Ok) { return result; }
		Document.nArchivedAtUs.reset();
		Document.nUpdatedAtUs = m_Clock();
		return this->store_document_(Document, _pOut);
	}

	E_DOCUMENT_RESULT C_DOCUMENT_SERVICE::ListSummaries(E_DOCUMENT_VIEW _eView, const std::string& _sQuery,
		std::vector<S_DOCUMENT_SUMMARY>* _pOut)
	{
		std::vector<domain::S_DOCUMENT> Documents;
		const auto listed = m_Repositories.ListDocuments(&Documents);
		if (listed != storage::E_REPO_RESULT::Ok) { return from_repo(listed); }
		std::erase_if(Documents,
			[_eView](const domain::S_DOCUMENT& _Document) { return !matches_view(_Document, _eView); });
		if (!filter_by_title(&Documents, _sQuery)) {
			m_Database.SetLastError(u8_text(u8"문서 제목 검색에 실패했습니다."));
			return E_DOCUMENT_RESULT::Invalid;
		}

		std::vector<S_DOCUMENT_SUMMARY> Summaries;
		for (domain::S_DOCUMENT& document : Documents) {
			std::vector<domain::S_CARD> Cards;
			const auto cards = m_Repositories.ListCards(document.sId, &Cards);
			if (cards != storage::E_REPO_RESULT::Ok) { return from_repo(cards); }
			S_DOCUMENT_SUMMARY Summary;
			for (const domain::S_CARD& card : Cards) {
				if (card.nDeletedAtUs.has_value()) { continue; }
				++Summary.nCardCount;
				Summary.nCharacterCount += count_codepoints(card.sBody);
			}
			Summary.Document = std::move(document);
			Summaries.push_back(std::move(Summary));
		}
		std::sort(Summaries.begin(), Summaries.end(),
			[](const S_DOCUMENT_SUMMARY& _Left, const S_DOCUMENT_SUMMARY& _Right) {
				const domain::S_DOCUMENT& left = _Left.Document;
				const domain::S_DOCUMENT& right = _Right.Document;
				if (left.nUpdatedAtUs != right.nUpdatedAtUs) { return left.nUpdatedAtUs > right.nUpdatedAtUs; }
				if (left.nCreatedAtUs != right.nCreatedAtUs) { return left.nCreatedAtUs > right.nCreatedAtUs; }
				return left.sId < right.sId;
			});
		*_pOut = std::move(Summaries);
		return E_DOCUMENT_RESULT::Ok;
	}
}
