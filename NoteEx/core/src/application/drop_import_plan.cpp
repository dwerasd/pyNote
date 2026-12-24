#include "pynote/core/application/drop_import_plan.h"

#include <set>
#include <stdexcept>
#include <utility>

namespace pynote::core::application
{
	namespace
	{
		E_DROP_IMPORT_FAILURE_KIND structural_failure(E_DROP_PATH_KIND kind)
		{
			switch (kind) {
			case E_DROP_PATH_KIND::NonLocal: return E_DROP_IMPORT_FAILURE_KIND::NonLocal;
			case E_DROP_PATH_KIND::Directory: return E_DROP_IMPORT_FAILURE_KIND::Directory;
			case E_DROP_PATH_KIND::Missing: return E_DROP_IMPORT_FAILURE_KIND::Missing;
			default: return E_DROP_IMPORT_FAILURE_KIND::NotRegular;
			}
		}

		std::string utf8(const char8_t* text)
		{
			return std::string(reinterpret_cast<const char*>(text));
		}

		// 원본 Path.name - 드라이브(X: 또는 UNC 서버\공유) 뒤의 마지막 조각이다(끝 구분자는
		// 버린다). 루트뿐이면 빈 문자열이다.
		std::string file_name(const std::string& path)
		{
			const auto separator = [](char c) { return c == '\\' || c == '/'; };
			std::size_t anchor = 0;
			if (path.size() >= 2 && separator(path[0]) && separator(path[1])) {
				// \\?\UNC\ 는 그 뒤의 서버\공유까지가 드라이브다.
				const bool longUnc = path.size() >= 8 && path[2] == '?' && separator(path[3])
					&& (path[4] | 0x20) == 'u' && (path[5] | 0x20) == 'n' && (path[6] | 0x20) == 'c'
					&& separator(path[7]);
				const std::size_t server = path.find_first_of("\\/", longUnc ? 8 : 2);
				const std::size_t share = server == std::string::npos
					? std::string::npos : path.find_first_of("\\/", server + 1);
				anchor = share == std::string::npos ? path.size() : share;
			}
			else if (path.size() >= 2 && path[1] == ':') {
				anchor = 2;
			}
			const std::size_t end = path.find_last_not_of("\\/");
			if (end == std::string::npos || end < anchor) { return {}; }
			const std::size_t slash = path.find_last_of("\\/", end);
			const std::size_t begin = slash == std::string::npos || slash < anchor ? anchor : slash + 1;
			return path.substr(begin, end - begin + 1);
		}

		std::string failure_line(const S_DROP_IMPORT_FAILURE& failure)
		{
			// 개수·빈 입력 거절은 파일에 귀속되지 않아 이름이 없다.
			if (failure.eKind == E_DROP_IMPORT_FAILURE_KIND::TooManyFiles) {
				return utf8(u8"한 번에 ") + std::to_string(MAX_DROP_IMPORT_CANDIDATES)
					+ utf8(u8"개 파일까지만 드롭할 수 있습니다.");
			}
			if (failure.eKind == E_DROP_IMPORT_FAILURE_KIND::NoFiles) {
				return utf8(u8"드롭된 파일이 없습니다.");
			}
			const std::string name = file_name(failure.sPath) + ": ";
			switch (failure.eKind) {
			case E_DROP_IMPORT_FAILURE_KIND::Missing:
				return name + utf8(u8"파일이 존재하지 않습니다.");
			case E_DROP_IMPORT_FAILURE_KIND::Directory:
				return name + utf8(u8"디렉터리는 가져올 수 없습니다.");
			case E_DROP_IMPORT_FAILURE_KIND::FileTooLarge:
				return name + utf8(u8"파일당 4 MiB 상한을 초과했습니다.");
			case E_DROP_IMPORT_FAILURE_KIND::TotalTooLarge:
				return name + utf8(u8"드롭 전체 4 MiB 상한을 초과했습니다.");
			case E_DROP_IMPORT_FAILURE_KIND::Blank:
				return name + utf8(u8"가져올 비어 있지 않은 문단이 없습니다.");
			case E_DROP_IMPORT_FAILURE_KIND::ReadFailed:
			case E_DROP_IMPORT_FAILURE_KIND::CreateFailed:
				return name + failure.sDetail;
			default:
				return name + utf8(u8"일반 파일이 아닙니다.");
			}
		}

		std::string section(const char8_t* title, const std::vector<std::string>& lines)
		{
			std::string text = utf8(title);
			for (const auto& line : lines) { text += "\n- " + line; }
			return text;
		}
	}

	std::optional<S_DROP_IMPORT_REPORT> BuildDropImportReport(
		const S_DROP_IMPORT_EXECUTION& execution, const std::vector<std::string>& connectionErrors)
	{
		std::vector<std::string> read;
		for (const auto& failure : execution.ReadFailures) { read.push_back(failure_line(failure)); }
		std::vector<std::string> creation;
		for (const auto& failure : execution.CreateFailures) { creation.push_back(failure_line(failure)); }
		creation.insert(creation.end(), connectionErrors.begin(), connectionErrors.end());
		if (read.empty() && creation.empty()) { return std::nullopt; }

		S_DROP_IMPORT_REPORT report;
		report.sTitle = utf8(u8"파일 드롭 실패");
		if (!read.empty()) { report.sMessage = section(u8"판독 실패:", read); }
		if (!creation.empty()) {
			if (!report.sMessage.empty()) { report.sMessage += "\n\n"; }
			report.sMessage += section(u8"생성/연결 실패:", creation);
		}
		return report;
	}

	C_DROP_IMPORT_COORDINATOR::C_DROP_IMPORT_COORDINATOR(const C_IMPORT_PIPELINE& pipeline,
		DropPathInspector inspector, BoundedFileReader reader,
		DropLeaveGate leaveGate, ImportCardCreator creator)
		: m_Pipeline(pipeline), m_Inspector(std::move(inspector)), m_Reader(std::move(reader)),
		  m_LeaveGate(std::move(leaveGate)), m_Creator(std::move(creator))
	{
		if (!m_Inspector || !m_Reader || !m_LeaveGate || !m_Creator) {
			throw std::invalid_argument("drop import ports are required");
		}
	}

	S_DROP_IMPORT_PLAN C_DROP_IMPORT_COORDINATOR::Prepare(const S_DROP_IMPORT_REQUEST& request) const
	{
		S_DROP_IMPORT_PLAN plan;
		plan.Request = request;
		if (request.Candidates.empty()) {
			plan.ReadFailures.push_back({{}, E_DROP_IMPORT_FAILURE_KIND::NoFiles, "no-files"});
			plan.bBatchFatal = true;
			return plan;
		}
		if (request.Candidates.size() > MAX_DROP_IMPORT_CANDIDATES) {
			plan.ReadFailures.push_back({{}, E_DROP_IMPORT_FAILURE_KIND::TooManyFiles, "too-many-files"});
			plan.bBatchFatal = true;
			return plan;
		}

		for (const auto& candidate : request.Candidates) {
			const auto kind = m_Inspector(candidate);
			if (kind != E_DROP_PATH_KIND::LocalRegularFile) {
				plan.ReadFailures.push_back({candidate.sPath, structural_failure(kind), "structural-reject"});
			}
		}
		if (!plan.ReadFailures.empty()) {
			plan.bBatchFatal = true;
			return plan;
		}

		std::set<std::string> seen;
		for (const auto& candidate : request.Candidates) {
			if (seen.insert(candidate.sStablePathKey).second) { plan.UniqueCandidates.push_back(candidate); }
		}

		std::size_t totalBytes = 0;
		for (const auto& candidate : plan.UniqueCandidates) {
			std::vector<std::uint8_t> snapshot;
			std::string error;
			if (!m_Reader(candidate.sPath, DROP_IMPORT_READ_LIMIT, &snapshot, &error)) {
				plan.ReadFailures.push_back({candidate.sPath, E_DROP_IMPORT_FAILURE_KIND::ReadFailed, std::move(error)});
				continue;
			}
			if (snapshot.size() > MAX_IMPORT_FILE_BYTES) {
				plan.ReadFailures.push_back({candidate.sPath, E_DROP_IMPORT_FAILURE_KIND::FileTooLarge, "file-too-large"});
				continue;
			}
			if (snapshot.size() > MAX_DROP_IMPORT_TOTAL_BYTES - totalBytes) {
				plan.ReadFailures.push_back({candidate.sPath, E_DROP_IMPORT_FAILURE_KIND::TotalTooLarge, "total-too-large"});
				plan.PreparedItems.clear();
				plan.bBatchFatal = true;
				return plan;
			}
			totalBytes += snapshot.size();
			S_IMPORT_PREPARATION preparation;
			const auto result = m_Pipeline.PrepareFromBytes(candidate.sPath, snapshot, &preparation);
			if (result == E_IMPORT_RESULT::Blank) {
				plan.ReadFailures.push_back({candidate.sPath, E_DROP_IMPORT_FAILURE_KIND::Blank, "blank"});
				continue;
			}
			if (result != E_IMPORT_RESULT::Ok) {
				plan.ReadFailures.push_back({candidate.sPath, E_DROP_IMPORT_FAILURE_KIND::ReadFailed, "prepare-failed"});
				continue;
			}
			plan.PreparedItems.push_back({candidate, std::move(snapshot), std::move(preparation.sText)});
		}
		return plan;
	}

	S_DROP_IMPORT_EXECUTION C_DROP_IMPORT_COORDINATOR::Execute(const S_DROP_IMPORT_PLAN& plan) const
	{
		S_DROP_IMPORT_EXECUTION execution;
		execution.sWindowId = plan.Request.sWindowId;
		execution.sDocumentId = plan.Request.sDocumentId;
		execution.sCorrelationId = plan.Request.sCorrelationId;
		execution.ReadFailures = plan.ReadFailures;
		if (plan.bBatchFatal || plan.PreparedItems.empty()) { return execution; }
		execution.bLeaveGateCalled = true;
		execution.bLeaveGateAccepted = m_LeaveGate(true);
		if (!execution.bLeaveGateAccepted) { return execution; }

		for (const auto& item : plan.PreparedItems) {
			std::string cardId;
			std::string error;
			if (!m_Creator(plan.Request.sDocumentId, item.sText,
				domain::E_CAPTURE_OPERATION_SOURCE::Import, &cardId, &error)) {
				execution.CreateFailures.push_back({item.Candidate.sPath,
					E_DROP_IMPORT_FAILURE_KIND::CreateFailed, std::move(error)});
				continue;
			}
			execution.CreatedCardIds.push_back(std::move(cardId));
		}
		if (execution.CreatedCardIds.size() == 1) {
			execution.ePostAction = E_DROP_IMPORT_POST_ACTION::ConnectOnlyCreated;
		}
		else if (execution.CreatedCardIds.size() > 1) {
			execution.ePostAction = E_DROP_IMPORT_POST_ACTION::RevealLastCreated;
		}
		return execution;
	}
}
