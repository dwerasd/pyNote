#include "pynote/core/application/draft_coordinator.h"

#include "pynote/core/application/file_binding_service.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/text/json_value.h"

#include <algorithm>
#include <format>
#include <span>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace pynote::core::application
{
	namespace
	{
		std::string u8_message(const char8_t* _pszText)
		{
			return reinterpret_cast<const char*>(_pszText);
		}
	}

	std::string C_REPOSITORY_DRAFT_STORE::LastError() const { return m_Database.LastError(); }

	DraftEmergencyWriter MakeFileDraftEmergencyWriter(std::filesystem::path _Directory,
		I_BINDING_FILE_SYSTEM& _FileSystem)
	{
		return [Directory = std::move(_Directory), pFileSystem = &_FileSystem](
			const S_DRAFT_EMERGENCY_PAYLOAD& _Payload) -> bool {
			std::error_code error;
			std::filesystem::create_directories(Directory, error);
			if (error) { return false; }

			const auto optional_text = [](const std::optional<std::string>& _Value) {
				return _Value ? text::JsonString(*_Value) : text::S_JSON_VALUE{};
			};
			text::S_JSON_VALUE root;
			root.eKind = text::E_JSON_KIND::Object;
			root.Set("draft_id", text::JsonString(_Payload.sDraftId));
			root.Set("document_id", text::JsonString(_Payload.sDocumentId));
			root.Set("card_id", optional_text(_Payload.sCardId));
			root.Set("base_revision_id", optional_text(_Payload.sBaseRevisionId));
			root.Set("draft_text", text::JsonString(_Payload.sDraftText));
			root.Set("cursor_position_qchar", text::JsonInteger(_Payload.nCursorPositionQchar));
			root.Set("written_at_us", text::JsonInteger(_Payload.nWrittenAtUs));
			const std::string body = text::JsonDump(root, text::E_JSON_STYLE::Compact);

			const std::string name = _Payload.sDraftId + ".json";
			const std::u8string targetPath =
				(Directory / std::filesystem::path(reinterpret_cast<const char8_t*>(name.c_str()))).u8string();
			const std::string target(targetPath.begin(), targetPath.end());
			// 대상을 직접 비우면 디스크가 가득 찬 재시도가 앞선 사본까지 지운다 - 같은 폴더의 임시
			// 파일에 다 쓴 뒤에만 교체한다.
			// CEILING: 디스크 플러시(FlushFileBuffers)는 하지 않는다 - 전원 단절까지 막으려면
			// platform 의 WriteAllBytes 에 플러시를 더한다.
			std::string temporary;
			if (!pFileSystem->CreateUniqueTemporaryPathFor(target, &temporary)) { return false; }
			const std::span<const std::uint8_t> bytes(
				reinterpret_cast<const std::uint8_t*>(body.data()), body.size());
			if (pFileSystem->WriteAllBytes(temporary, bytes) && pFileSystem->Replace(temporary, target)) {
				return true;
			}
			pFileSystem->Remove(temporary);
			return false;
		};
	}

	C_REPOSITORY_DRAFT_STORE::C_REPOSITORY_DRAFT_STORE(storage::C_DATABASE& _Database,
		storage::C_REPOSITORIES& _Repositories)
		: m_Database(_Database), m_Repositories(_Repositories) {}

	storage::E_REPO_RESULT C_REPOSITORY_DRAFT_STORE::ListDocuments(
		std::vector<domain::S_DOCUMENT>* _pOut) { return m_Repositories.ListDocuments(_pOut); }
	storage::E_REPO_RESULT C_REPOSITORY_DRAFT_STORE::GetDocument(
		const std::string& _sId, domain::S_DOCUMENT* _pOut) { return m_Repositories.GetDocument(_sId, _pOut); }
	storage::E_REPO_RESULT C_REPOSITORY_DRAFT_STORE::ListDrafts(
		const std::string& _sDocumentId, std::vector<domain::S_DRAFT>* _pOut)
		{ return m_Repositories.ListDrafts(_sDocumentId, _pOut); }
	storage::E_REPO_RESULT C_REPOSITORY_DRAFT_STORE::GetDraft(
		const std::string& _sId, domain::S_DRAFT* _pOut) { return m_Repositories.GetDraft(_sId, _pOut); }
	storage::E_REPO_RESULT C_REPOSITORY_DRAFT_STORE::GetCard(
		const std::string& _sId, domain::S_CARD* _pOut) { return m_Repositories.GetCard(_sId, _pOut); }
	storage::E_REPO_RESULT C_REPOSITORY_DRAFT_STORE::GetRevision(
		const std::string& _sId, domain::S_CARD_REVISION* _pOut)
		{ return m_Repositories.GetRevision(_sId, _pOut); }

	storage::E_REPO_RESULT C_REPOSITORY_DRAFT_STORE::UpsertDraft(const domain::S_DRAFT& _Draft)
	{
		// 이 문구가 실패 통지에 실린다. 연결이 닫혔거나 중첩이면 C_TRANSACTION 이 사유를 남기지
		// 않으므로 앞선 무관한 오류를 먼저 비운다(BEGIN 실패면 SQLite 문구가 남는다).
		m_Database.SetLastError({});
		storage::C_TRANSACTION transaction(m_Database);
		if (!transaction.IsActive()) {
			if (m_Database.LastError().empty()) {
				m_Database.SetLastError(u8_message(m_Database.IsOpen()
					? u8"중첩 트랜잭션은 지원하지 않습니다." : u8"연결이 열려 있지 않습니다."));
			}
			return storage::E_REPO_RESULT::Failed;
		}
		domain::S_DRAFT existing;
		const auto found = m_Repositories.GetDraft(_Draft.sId, &existing);
		storage::E_REPO_RESULT result = storage::E_REPO_RESULT::Failed;
		if (found == storage::E_REPO_RESULT::NotFound) { result = m_Repositories.CreateDraft(_Draft); }
		else if (found == storage::E_REPO_RESULT::Ok) { result = m_Repositories.UpdateDraft(_Draft); }
		else { return found; }
		if (result != storage::E_REPO_RESULT::Ok) { return result; }
		return transaction.Commit() ? storage::E_REPO_RESULT::Ok : storage::E_REPO_RESULT::Failed;
	}

	storage::E_REPO_RESULT C_REPOSITORY_DRAFT_STORE::DeleteDraft(const std::string& _sId)
	{
		storage::C_TRANSACTION transaction(m_Database);
		if (!transaction.IsActive()) { return storage::E_REPO_RESULT::Failed; }
		domain::S_DRAFT existing;
		const auto found = m_Repositories.GetDraft(_sId, &existing);
		if (found != storage::E_REPO_RESULT::Ok) { return found; }
		const auto result = m_Repositories.DeleteDraft(_sId);
		if (result != storage::E_REPO_RESULT::Ok) { return result; }
		return transaction.Commit() ? storage::E_REPO_RESULT::Ok : storage::E_REPO_RESULT::Failed;
	}

	C_DRAFT_COORDINATOR::C_DRAFT_COORDINATOR(I_DRAFT_STORE& _Store, std::int64_t _nIdleMs,
		DraftClock _WallClockUs, DraftClock _AgeClockUs, DraftClock _PerformanceClockNs,
		DraftIdFactory _IdFactory, DraftTextHash _TextHash, DraftSchedulerSink _Scheduler,
		DraftProtectedSink _Protected, DraftFailedSink _Failed, DraftEmergencyWriter _EmergencyWriter)
		: m_Store(_Store), m_nIdleMs(_nIdleMs), m_WallClockUs(std::move(_WallClockUs)),
		  m_AgeClockUs(std::move(_AgeClockUs)), m_PerformanceClockNs(std::move(_PerformanceClockNs)),
		  m_IdFactory(std::move(_IdFactory)), m_TextHash(std::move(_TextHash)),
		  m_Scheduler(std::move(_Scheduler)), m_Protected(std::move(_Protected)),
		  m_Failed(std::move(_Failed)), m_EmergencyWriter(std::move(_EmergencyWriter))
	{
		if (m_nIdleMs < 0) { throw std::invalid_argument("draft idle interval must be nonnegative"); }
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::result_(E_DRAFT_OUTCOME _eOutcome,
		storage::E_REPO_RESULT _eStorage) const
	{
		S_DRAFT_OPERATION_RESULT result;
		result.eOutcome = _eOutcome;
		result.eStorageResult = _eStorage;
		return result;
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::session_result_(E_DRAFT_OUTCOME _eOutcome,
		const S_STATE& _State) const
	{
		auto result = this->result_(_eOutcome);
		result.Session = _State.Session;
		return result;
	}

	void C_DRAFT_COORDINATOR::SetIdleMs(std::int64_t _nIdleMs)
	{
		if (_nIdleMs < 0) { throw std::invalid_argument("draft idle interval must be nonnegative"); }
		m_nIdleMs = _nIdleMs;
		for (auto& [id, state] : m_States) {
			(void)id;
			if (state.nActiveGeneration) { this->arm_(state); }
		}
	}

	void C_DRAFT_COORDINATOR::SetLogSink(DraftLogSink _Log) { m_Log = std::move(_Log); }

	void C_DRAFT_COORDINATOR::log_(E_DRAFT_LOG_LEVEL _eLevel, const std::string& _sMessage) const
	{
		if (m_Log) { m_Log(_eLevel, _sMessage); }
	}

	C_DRAFT_COORDINATOR::S_STATE& C_DRAFT_COORDINATOR::install_state_(S_STATE _State)
	{
		// 원본은 session·확정 본문 사전만 갈아 끼운다. 같은 ID 를 다시 열어도 붙여넣기 여부·IME·
		// 타이머·보호 시각·중복 기록 키는 남는다(release_session 만 지운다).
		const auto [entry, inserted] = m_States.try_emplace(_State.Session.sDraftId);
		if (inserted) { entry->second = std::move(_State); }
		else {
			entry->second.Session = std::move(_State.Session);
			entry->second.sCommittedText = std::move(_State.sCommittedText);
		}
		return entry->second;
	}

	void C_DRAFT_COORDINATOR::arm_(S_STATE& _State)
	{
		if (_State.nActiveGeneration) { this->cancel_(_State); }
		const auto generation = ++m_nNextGeneration;
		_State.nActiveGeneration = generation;
		if (m_Scheduler) {
			m_Scheduler({ E_DRAFT_SCHEDULER_ACTION::Arm, _State.Session.sDraftId,
				generation, m_nIdleMs });
		}
	}

	void C_DRAFT_COORDINATOR::cancel_(S_STATE& _State)
	{
		if (!_State.nActiveGeneration) { return; }
		if (m_Scheduler) {
			m_Scheduler({ E_DRAFT_SCHEDULER_ACTION::Cancel, _State.Session.sDraftId,
				*_State.nActiveGeneration, 0 });
		}
		_State.nActiveGeneration.reset();
	}

	bool C_DRAFT_COORDINATOR::hash_matches_(const domain::S_DRAFT& _Draft)
	{
		return m_TextHash(_Draft.sDraftText) == _Draft.sDraftHash;
	}

	C_DRAFT_COORDINATOR::S_STATE C_DRAFT_COORDINATOR::state_from_draft_(
		const domain::S_DRAFT& _Draft, std::string _sCommittedText) const
	{
		S_STATE state;
		state.Session.sDraftId = _Draft.sId;
		state.Session.sDocumentId = _Draft.sDocumentId;
		state.Session.sCardId = _Draft.sCardId;
		state.Session.sBaseRevisionId = _Draft.sBaseRevisionId;
		state.Session.sText = _Draft.sDraftText;
		state.Session.bDirty = _Draft.sDraftText != _sCommittedText;
		state.Session.nCursorPositionQchar = _Draft.nCursorPositionQchar;
		state.sCommittedText = std::move(_sCommittedText);
		return state;
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::OpenCard(const domain::S_CARD& _Card,
		std::optional<E_DRAFT_DISPOSITION> _Disposition)
	{
		std::vector<domain::S_DRAFT> drafts;
		const auto listed = m_Store.ListDrafts(_Card.sDocumentId, &drafts);
		if (listed != storage::E_REPO_RESULT::Ok) {
			return this->result_(E_DRAFT_OUTCOME::StorageFailure, listed);
		}
		const auto found = std::find_if(drafts.begin(), drafts.end(), [&_Card](const auto& draft) {
			return draft.sCardId && *draft.sCardId == _Card.sId;
		});
		if (found != drafts.end()) {
			if (_Disposition == E_DRAFT_DISPOSITION::Discard) {
				const auto discarded = this->DiscardDraft(found->sId);
				if (discarded.eOutcome != E_DRAFT_OUTCOME::Ok) { return discarded; }
			} else {
				if (!this->hash_matches_(*found)) {
					this->log_(E_DRAFT_LOG_LEVEL::Error, u8_message(
						u8"해시가 일치하지 않는 recovery draft의 복구·편집 진입을 차단합니다: ") + found->sId);
					return this->result_(E_DRAFT_OUTCOME::Corrupt);
				}
				if (!_Disposition || *_Disposition == E_DRAFT_DISPOSITION::Later) {
					return this->result_(E_DRAFT_OUTCOME::NoOp);
				}
				return this->session_result_(E_DRAFT_OUTCOME::Ok,
					this->install_state_(this->state_from_draft_(*found, _Card.sBody)));
			}
		}

		S_STATE state;
		state.Session.sDraftId = m_IdFactory();
		state.Session.sDocumentId = _Card.sDocumentId;
		state.Session.sCardId = _Card.sId;
		state.Session.sBaseRevisionId = _Card.sCurrentRevisionId;
		state.Session.sText = _Card.sBody;
		state.sCommittedText = _Card.sBody;
		return this->session_result_(E_DRAFT_OUTCOME::Ok, this->install_state_(std::move(state)));
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::OpenNew(const std::string& _sDocumentId)
	{
		domain::S_DOCUMENT document;
		const auto documentResult = m_Store.GetDocument(_sDocumentId, &document);
		if (documentResult == storage::E_REPO_RESULT::NotFound) {
			return this->result_(E_DRAFT_OUTCOME::NotFound, documentResult);
		}
		if (documentResult != storage::E_REPO_RESULT::Ok) {
			return this->result_(E_DRAFT_OUTCOME::StorageFailure, documentResult);
		}
		std::vector<domain::S_DRAFT> drafts;
		const auto listed = m_Store.ListDrafts(_sDocumentId, &drafts);
		if (listed != storage::E_REPO_RESULT::Ok) {
			return this->result_(E_DRAFT_OUTCOME::StorageFailure, listed);
		}
		auto found = drafts.end();
		std::size_t newCount = 0;
		for (auto it = drafts.begin(); it != drafts.end(); ++it) {
			if (it->eDraftKind != domain::E_DRAFT_KIND::New) { continue; }
			++newCount;
			if (found == drafts.end() || std::tie(found->nUpdatedAtUs, found->sId) <
				std::tie(it->nUpdatedAtUs, it->sId)) { found = it; }
		}
		if (found != drafts.end()) {
			if (!this->hash_matches_(*found)) {
				this->log_(E_DRAFT_LOG_LEVEL::Error, u8_message(
					u8"해시가 일치하지 않는 recovery draft의 복구·편집 진입을 차단합니다: ") + found->sId);
				return this->result_(E_DRAFT_OUTCOME::Corrupt);
			}
			auto& installed = this->install_state_(this->state_from_draft_(*found, ""));
			this->log_(E_DRAFT_LOG_LEVEL::Info, u8_message(u8"문서 입력기에 new recovery draft를 복원했습니다: document=")
				+ _sDocumentId + " draft=" + found->sId);
			if (newCount > 1) {
				this->log_(E_DRAFT_LOG_LEVEL::Warning, u8_message(
					u8"문서에 new recovery draft가 여러 건 있어 최신 항목을 복원했습니다: document=")
					+ _sDocumentId + " count=" + std::to_string(newCount));
			}
			return this->session_result_(E_DRAFT_OUTCOME::Ok, installed);
		}
		S_STATE state;
		state.Session.sDraftId = m_IdFactory();
		state.Session.sDocumentId = _sDocumentId;
		return this->session_result_(E_DRAFT_OUTCOME::Ok, this->install_state_(std::move(state)));
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::UpdateSession(const std::string& _sDraftId,
		std::string _sText, std::int64_t _nCursorPositionQchar, bool _bIncludesPaste)
	{
		// 원본 순서: 커서 검사가 session 조회보다 먼저다.
		if (_nCursorPositionQchar < 0) { return this->result_(E_DRAFT_OUTCOME::Invalid); }
		auto found = m_States.find(_sDraftId);
		if (found == m_States.end()) { return this->result_(E_DRAFT_OUTCOME::NotFound); }
		auto& state = found->second;
		state.Session.sText = std::move(_sText);
		state.Session.nCursorPositionQchar = _nCursorPositionQchar;
		state.Session.bDirty = state.Session.sText != state.sCommittedText;
		state.bIncludesPaste = state.bIncludesPaste || _bIncludesPaste;
		if (!state.Session.bDirty) {
			this->cancel_(state);
			state.nAgeCheckpointUs.reset();
			return this->session_result_(E_DRAFT_OUTCOME::Ok, state);
		}
		const auto now = m_AgeClockUs();
		if (!state.nAgeCheckpointUs) { state.nAgeCheckpointUs = now; }
		else if (now - *state.nAgeCheckpointUs >= m_nIdleMs * 1000) {
			// 통지 수신자가 호출자의 ID 문자열을 지우거나 바꿀 수 있어 통지 전에 복사한다.
			const std::string draftId = _sDraftId;
			(void)this->safe_protect_(draftId);
			// 보호 통지 수신자가 세션을 해제했으면 매달린 참조를 쓰지 않고 타이머도 걸지 않는다.
			found = m_States.find(draftId);
			if (found == m_States.end()) { return this->result_(E_DRAFT_OUTCOME::Ok); }
		}
		auto& current = found->second;
		if (!current.bComposing) { this->arm_(current); }
		return this->session_result_(E_DRAFT_OUTCOME::Ok, current);
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::SetImeComposing(
		const std::string& _sDraftId, bool _bComposing)
	{
		auto found = m_States.find(_sDraftId);
		if (found == m_States.end()) { return this->result_(E_DRAFT_OUTCOME::NotFound); }
		auto& state = found->second;
		const bool wasComposing = state.bComposing;
		state.bComposing = _bComposing;
		if (_bComposing) { this->cancel_(state); }
		else if (wasComposing && state.Session.bDirty) { this->arm_(state); }
		return this->session_result_(E_DRAFT_OUTCOME::Ok, state);
	}

	bool C_DRAFT_COORDINATOR::IsImeComposing(const std::string& _sDraftId) const
	{
		const auto found = m_States.find(_sDraftId);
		return found != m_States.end() && found->second.bComposing;
	}

	bool C_DRAFT_COORDINATOR::IncludesPaste(const std::string& _sDraftId) const
	{
		const auto found = m_States.find(_sDraftId);
		return found != m_States.end() && found->second.bIncludesPaste;
	}

	C_DRAFT_COORDINATOR::S_SNAPSHOT C_DRAFT_COORDINATOR::snapshot_(const S_STATE& _State) const
	{
		return { _State.Session.sDraftId, _State.Session.sDocumentId, _State.Session.sCardId,
			_State.Session.sBaseRevisionId, _State.Session.sText,
			_State.Session.nCursorPositionQchar };
	}

	void C_DRAFT_COORDINATOR::report_failure_(const S_STATE& _State,
		storage::E_REPO_RESULT _eStorage)
	{
		const std::string message = m_Store.LastError();
		this->log_(E_DRAFT_LOG_LEVEL::Error,
			u8_message(u8"recovery draft 저장에 실패했습니다: ") + _State.Session.sDraftId);
		// 원본 순서: 비상 복사를 먼저 남기고 통지한다 - 통지 수신자가 멈추거나 세션을 풀어도
		// 본문은 이미 파일에 있다.
		if (m_EmergencyWriter) {
			const S_DRAFT_EMERGENCY_PAYLOAD payload{ _State.Session.sDraftId,
				_State.Session.sDocumentId, _State.Session.sCardId, _State.Session.sBaseRevisionId,
				_State.Session.sText, _State.Session.nCursorPositionQchar, m_WallClockUs() };
			bool bWritten = false;
			try { bWritten = m_EmergencyWriter(payload); } catch (...) { }
			if (!bWritten) {
				this->log_(E_DRAFT_LOG_LEVEL::Error,
					u8_message(u8"비상 recovery 파일 저장에도 실패했습니다: ") + payload.sDraftId);
			}
		}
		if (m_Failed) {
			// 원본 Qt 신호처럼 수신자 예외는 밖으로 내보내지 않는다. 수신자가 세션을 풀 수 있어
			// _State 는 통지 뒤에 읽지 않는다.
			const S_DRAFT_FAILED_EVENT event{ _State.Session.sDraftId, _eStorage, message };
			try { m_Failed(event); }
			catch (...) {
				this->log_(E_DRAFT_LOG_LEVEL::Error,
					u8_message(u8"초안 저장 실패 통지 수신자가 예외를 던졌습니다: ") + event.sDraftId);
			}
		}
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::write_snapshot_(S_STATE& _State,
		const S_SNAPSHOT& _Snapshot, const std::string& _sHash)
	{
		const auto started = m_PerformanceClockNs();
		domain::S_DRAFT draft;
		draft.sId = _Snapshot.sDraftId;
		draft.sDocumentId = _Snapshot.sDocumentId;
		draft.sCardId = _Snapshot.sCardId;
		draft.eDraftKind = _Snapshot.sCardId ? domain::E_DRAFT_KIND::Edit : domain::E_DRAFT_KIND::New;
		draft.sBaseRevisionId = _Snapshot.sBaseRevisionId;
		draft.sDraftText = _Snapshot.sText;
		draft.sDraftHash = _sHash;
		draft.nCursorPositionQchar = _Snapshot.nCursorPositionQchar;
		draft.nUpdatedAtUs = m_WallClockUs();
		const auto stored = m_Store.UpsertDraft(draft);
		if (stored != storage::E_REPO_RESULT::Ok) {
			this->report_failure_(_State, stored);
			return this->result_(E_DRAFT_OUTCOME::StorageFailure, stored);
		}

		_State.LastWrittenKey = std::make_pair(_sHash, _Snapshot.nCursorPositionQchar);
		_State.nAgeCheckpointUs = m_AgeClockUs();
		const auto elapsedNs = (std::max)(std::int64_t{ 0 }, m_PerformanceClockNs() - started);
		S_DRAFT_WRITE_MEASUREMENT measurement{ draft.sId, _Snapshot.sText.size(),
			static_cast<double>(elapsedNs) / 1000000.0 };
		this->log_(E_DRAFT_LOG_LEVEL::Info, u8_message(u8"draft recovery 쓰기 지연: draft=") + draft.sId
			+ " bytes=" + std::to_string(measurement.nTextBytes)
			+ " elapsed_ms=" + std::format("{:.3f}", measurement.dElapsedMs));
		if (m_Protected) {
			// 이미 커밋된 쓰기다 - 수신자 예외가 결과를 바꾸거나 대기 snapshot 을 남기면 안 된다.
			try { m_Protected({ draft.sId, draft.nUpdatedAtUs, measurement }); }
			catch (...) {
				this->log_(E_DRAFT_LOG_LEVEL::Error,
					u8_message(u8"초안 보호 통지 수신자가 예외를 던졌습니다: ") + draft.sId);
			}
		}
		auto result = this->result_(E_DRAFT_OUTCOME::Ok);
		result.Measurement = measurement;
		return result;
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::ProtectNow(const std::string& _sDraftId)
	{
		auto found = m_States.find(_sDraftId);
		if (found == m_States.end()) { return this->result_(E_DRAFT_OUTCOME::NotFound); }
		auto* pState = &found->second;
		if (!pState->Session.bDirty || pState->bComposing) { return this->result_(E_DRAFT_OUTCOME::NoOp); }
		const auto current = this->snapshot_(*pState);
		if (pState->bWriteInProgress) {
			pState->QueuedSnapshot = current;
			return this->result_(E_DRAFT_OUTCOME::NoOp);
		}

		// 원본 finally: 쓰기 중 표시는 예외·세션 해제와 무관하게 내린다.
		struct S_WRITE_GUARD
		{
			std::unordered_map<std::string, S_STATE>& States;
			const std::string sDraftId;
			~S_WRITE_GUARD()
			{
				const auto entry = States.find(sDraftId);
				if (entry != States.end()) { entry->second.bWriteInProgress = false; }
			}
		} const guard{ m_States, _sDraftId };
		pState->bWriteInProgress = true;
		S_DRAFT_OPERATION_RESULT finalResult = this->result_(E_DRAFT_OUTCOME::NoOp);
		std::optional<S_SNAPSHOT> pending = current;
		while (pending) {
			const std::string hash = m_TextHash(pending->sText);
			const auto key = std::make_pair(hash, pending->nCursorPositionQchar);
			if (pState->LastWrittenKey && *pState->LastWrittenKey == key) {
				pState->nAgeCheckpointUs = m_AgeClockUs();
			} else {
				finalResult = this->write_snapshot_(*pState, *pending, hash);
				// 보호·실패 통지 수신자가 세션을 해제할 수 있으므로 다시 찾는다.
				found = m_States.find(guard.sDraftId);
				if (found == m_States.end()) { break; }
				pState = &found->second;
				if (finalResult.eOutcome == E_DRAFT_OUTCOME::StorageFailure) {
					pState->QueuedSnapshot.reset();
					break;
				}
			}
			pending = std::move(pState->QueuedSnapshot);
			pState->QueuedSnapshot.reset();
		}
		return finalResult;
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::safe_protect_(const std::string& _sDraftId)
	{
		// 원본 _protect_safely: 타이머·입력 경로의 보호 예외는 삼킨다(쓰기 실패는 이미 통지·비상
		// 복사를 거친다).
		try { return this->ProtectNow(_sDraftId); }
		catch (...) {
			return this->result_(E_DRAFT_OUTCOME::StorageFailure, storage::E_REPO_RESULT::Failed);
		}
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::OnTimer(
		const std::string& _sDraftId, std::uint64_t _nGeneration)
	{
		auto found = m_States.find(_sDraftId);
		if (found == m_States.end()) { return this->result_(E_DRAFT_OUTCOME::NoOp); }
		auto& state = found->second;
		if (!state.nActiveGeneration || *state.nActiveGeneration != _nGeneration) {
			return this->result_(E_DRAFT_OUTCOME::NoOp);
		}
		state.nActiveGeneration.reset();
		return this->safe_protect_(_sDraftId);
	}

	S_DRAFT_CANDIDATES_RESULT C_DRAFT_COORDINATOR::RecoveryCandidates(
		const std::optional<std::string>& _sDocumentId)
	{
		S_DRAFT_CANDIDATES_RESULT output;
		std::vector<std::string> documentIds;
		if (_sDocumentId) { documentIds.push_back(*_sDocumentId); }
		else {
			std::vector<domain::S_DOCUMENT> documents;
			const auto listed = m_Store.ListDocuments(&documents);
			if (listed != storage::E_REPO_RESULT::Ok) {
				output.eOutcome = E_DRAFT_OUTCOME::StorageFailure;
				output.eStorageResult = listed;
				return output;
			}
			for (const auto& document : documents) { documentIds.push_back(document.sId); }
		}

		for (const auto& documentId : documentIds) {
			std::vector<domain::S_DRAFT> drafts;
			const auto listed = m_Store.ListDrafts(documentId, &drafts);
			if (listed != storage::E_REPO_RESULT::Ok) {
				output.Candidates.clear();
				output.eOutcome = E_DRAFT_OUTCOME::StorageFailure;
				output.eStorageResult = listed;
				return output;
			}
			for (const auto& draft : drafts) {
				if (draft.eDraftKind == domain::E_DRAFT_KIND::New) { continue; }
				if (!this->hash_matches_(draft)) {
					this->log_(E_DRAFT_LOG_LEVEL::Error, u8_message(
						u8"해시가 일치하지 않는 recovery draft를 복구 목록에서 차단합니다: ") + draft.sId);
					continue;
				}
				S_DRAFT_RECOVERY_CANDIDATE candidate;
				candidate.Draft = draft;
				if (draft.sCardId) {
					domain::S_CARD card;
					const auto cardResult = m_Store.GetCard(*draft.sCardId, &card);
					if (cardResult == storage::E_REPO_RESULT::Ok) {
						candidate.sCommittedText = card.sBody;
						candidate.sCommittedRevisionId = card.sCurrentRevisionId;
						if (card.sCurrentRevisionId) {
							domain::S_CARD_REVISION revision;
							const auto revisionResult = m_Store.GetRevision(*card.sCurrentRevisionId, &revision);
							if (revisionResult == storage::E_REPO_RESULT::Ok) {
								candidate.bCommittedIsNewer = draft.nUpdatedAtUs <= revision.nCreatedAtUs;
							} else if (revisionResult != storage::E_REPO_RESULT::NotFound) {
								output.Candidates.clear(); output.eOutcome = E_DRAFT_OUTCOME::StorageFailure;
								output.eStorageResult = revisionResult; return output;
							}
						}
					} else if (cardResult != storage::E_REPO_RESULT::NotFound) {
						output.Candidates.clear(); output.eOutcome = E_DRAFT_OUTCOME::StorageFailure;
						output.eStorageResult = cardResult; return output;
					}
				}
				output.Candidates.push_back(std::move(candidate));
			}
		}
		return output;
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::ResolveCandidate(
		const std::string& _sDraftId, E_DRAFT_DISPOSITION _Disposition)
	{
		domain::S_DRAFT draft;
		const auto found = m_Store.GetDraft(_sDraftId, &draft);
		if (found == storage::E_REPO_RESULT::NotFound) {
			return this->result_(E_DRAFT_OUTCOME::NotFound, found);
		}
		if (found != storage::E_REPO_RESULT::Ok) {
			return this->result_(E_DRAFT_OUTCOME::StorageFailure, found);
		}
		if (_Disposition == E_DRAFT_DISPOSITION::Later) { return this->result_(E_DRAFT_OUTCOME::NoOp); }
		if (_Disposition == E_DRAFT_DISPOSITION::Discard) { return this->DiscardDraft(_sDraftId); }
		if (!this->hash_matches_(draft)) {
			this->log_(E_DRAFT_LOG_LEVEL::Error, u8_message(
				u8"해시가 일치하지 않는 recovery draft의 복구·편집 진입을 차단합니다: ") + draft.sId);
			return this->result_(E_DRAFT_OUTCOME::Corrupt);
		}
		std::string committed;
		if (draft.sCardId) {
			domain::S_CARD card;
			const auto cardResult = m_Store.GetCard(*draft.sCardId, &card);
			if (cardResult == storage::E_REPO_RESULT::NotFound) {
				return this->result_(E_DRAFT_OUTCOME::NotFound, cardResult);
			}
			if (cardResult != storage::E_REPO_RESULT::Ok) {
				return this->result_(E_DRAFT_OUTCOME::StorageFailure, cardResult);
			}
			committed = card.sBody;
		}
		return this->session_result_(E_DRAFT_OUTCOME::Ok,
			this->install_state_(this->state_from_draft_(draft, std::move(committed))));
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::DiscardDraft(const std::string& _sDraftId)
	{
		const auto deleted = m_Store.DeleteDraft(_sDraftId);
		if (deleted != storage::E_REPO_RESULT::Ok && deleted != storage::E_REPO_RESULT::NotFound) {
			this->log_(E_DRAFT_LOG_LEVEL::Error,
				u8_message(u8"recovery draft 삭제에 실패했습니다: ") + _sDraftId);
			return this->result_(E_DRAFT_OUTCOME::StorageFailure, deleted);
		}
		// 원본은 없는 행 삭제도 성공이라 중복 기록 키를 항상 버린다.
		auto state = m_States.find(_sDraftId);
		if (state != m_States.end()) { state->second.LastWrittenKey.reset(); }
		if (deleted == storage::E_REPO_RESULT::NotFound) {
			return this->result_(E_DRAFT_OUTCOME::NotFound, deleted);
		}
		return this->result_(E_DRAFT_OUTCOME::Ok);
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::ReleaseSession(const std::string& _sDraftId)
	{
		auto found = m_States.find(_sDraftId);
		if (found == m_States.end()) { return this->result_(E_DRAFT_OUTCOME::NotFound); }
		this->cancel_(found->second);
		m_States.erase(found);
		return this->result_(E_DRAFT_OUTCOME::Ok);
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::DiscardSession(const std::string& _sDraftId)
	{
		// 원본 순서: 타이머 정지가 먼저다 - 삭제가 실패해도 버린 초안이 유휴 타이머로 다시 기록되지 않는다.
		const auto state = m_States.find(_sDraftId);
		if (state != m_States.end()) { this->cancel_(state->second); }
		// 원본은 저장된 초안이 있을 때만 삭제한다(없으면 쓰기 잠금을 잡지 않는다).
		domain::S_DRAFT existing;
		const auto found = m_Store.GetDraft(_sDraftId, &existing);
		if (found != storage::E_REPO_RESULT::Ok && found != storage::E_REPO_RESULT::NotFound) {
			return this->result_(E_DRAFT_OUTCOME::StorageFailure, found);
		}
		if (found == storage::E_REPO_RESULT::Ok) {
			const auto discarded = this->DiscardDraft(_sDraftId);
			if (discarded.eOutcome != E_DRAFT_OUTCOME::Ok && discarded.eOutcome != E_DRAFT_OUTCOME::NotFound) {
				return discarded;
			}
		}
		// 원본 release_session 은 모르는 ID 에도 조용하다.
		(void)this->ReleaseSession(_sDraftId);
		return this->result_(E_DRAFT_OUTCOME::Ok);
	}

	S_DRAFT_OPERATION_RESULT C_DRAFT_COORDINATOR::CompleteSave(const std::string& _sDraftId,
		std::string _sCommittedText, std::optional<std::string> _sRevisionId)
	{
		auto found = m_States.find(_sDraftId);
		if (found == m_States.end()) { return this->result_(E_DRAFT_OUTCOME::NotFound); }
		auto& state = found->second;
		this->cancel_(state);
		state.Session.sText = _sCommittedText;
		state.sCommittedText = std::move(_sCommittedText);
		state.Session.sBaseRevisionId = std::move(_sRevisionId);
		state.Session.bDirty = false;
		state.bIncludesPaste = false;
		state.nAgeCheckpointUs.reset();
		state.LastWrittenKey.reset();
		return this->session_result_(E_DRAFT_OUTCOME::Ok, state);
	}

	std::optional<S_DRAFT_SESSION> C_DRAFT_COORDINATOR::Session(const std::string& _sDraftId) const
	{
		const auto found = m_States.find(_sDraftId);
		return found == m_States.end() ? std::nullopt : std::optional<S_DRAFT_SESSION>(found->second.Session);
	}

	std::vector<S_DOCUMENT_RECOVERY_PLAN> C_DRAFT_COORDINATOR::BuildRecoveryPlans(
		const std::vector<S_DRAFT_RECOVERY_CANDIDATE>& _Candidates,
		const std::vector<std::pair<std::string, std::optional<std::string>>>& _OpenedEditorCards)
	{
		std::vector<std::string> documentOrder;
		std::unordered_map<std::string, std::vector<std::string>> cards;
		std::unordered_map<std::string, std::unordered_set<std::string>> seen;
		for (const auto& candidate : _Candidates) {
			if (!candidate.Draft.sCardId) { continue; }
			const auto& documentId = candidate.Draft.sDocumentId;
			if (cards.find(documentId) == cards.end()) { documentOrder.push_back(documentId); }
			if (seen[documentId].insert(*candidate.Draft.sCardId).second) {
				cards[documentId].push_back(*candidate.Draft.sCardId);
			}
		}
		std::unordered_map<std::string, std::optional<std::string>> opened;
		for (const auto& value : _OpenedEditorCards) { opened[value.first] = value.second; }
		std::vector<S_DOCUMENT_RECOVERY_PLAN> plans;
		for (const auto& documentId : documentOrder) {
			const auto& candidates = cards.at(documentId);
			std::string display = candidates.front();
			const auto current = opened.find(documentId);
			if (current != opened.end() && current->second &&
				std::find(candidates.begin(), candidates.end(), *current->second) != candidates.end()) {
				display = *current->second;
			}
			S_DOCUMENT_RECOVERY_PLAN plan{ documentId, display, {} };
			for (const auto& card : candidates) { if (card != display) { plan.DeferredCardIds.push_back(card); } }
			plans.push_back(std::move(plan));
		}
		return plans;
	}
}
