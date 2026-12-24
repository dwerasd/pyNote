#include "pynote/core/application/document_service.h"

#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "../text/python_text_detail.h"

#include <set>
#include <utility>
#include <vector>

namespace pynote::core::application
{
	namespace
	{
		std::string u8_text(const char8_t* _pszText) { return std::string(reinterpret_cast<const char*>(_pszText)); }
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
}
