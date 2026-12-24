#pragma once

// 초안 보호·저장 이식 시험(PLAN-W6-0001~0008, 0144~0162)의 공용 받침이다. 원본 pytest 의
// database·repositories 픽스처와 주입 시계를 옮기고, QTimer 자리에는 가상 시각으로만 흐르는
// 타이머를 둔다(실시간 대기 없음).

#include <catch_amalgamated.hpp>

#include "pynote/core/application/draft_coordinator.h"
#include "pynote/core/application/save_coordinator.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/migration_runner.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/platform/win32_file_binding_support.h"

#include <sqlite3/sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace pynote::core::application
{
	// 초안·저장 시험이 쓰는 한 인자 모양 - 제품 writer 에 실제 Win32 파일 연산을 넣어 준다.
	inline DraftEmergencyWriter MakeFileDraftEmergencyWriter(std::filesystem::path _Directory)
	{
		static pynote::platform::C_WIN32_BINDING_FILE_SYSTEM fileSystem;
		return MakeFileDraftEmergencyWriter(std::move(_Directory), fileSystem);
	}
}

namespace draft_port_test
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;

	inline std::string Utf8(const char8_t* _pszText)
	{
		return reinterpret_cast<const char*>(_pszText);
	}

	// 프로세스·호출마다 다른 임시 폴더. 끝나면 통째로 지운다.
	class TempDirectory
	{
	public:
		TempDirectory()
		{
			static int sequence = 0;
			path_ = std::filesystem::temp_directory_path() /
				("noteex_draft_port_" + std::to_string(::GetCurrentProcessId()) + "_" + std::to_string(++sequence));
			std::error_code error;
			std::filesystem::remove_all(path_, error);
			std::filesystem::create_directories(path_, error);
			REQUIRE_FALSE(error);
		}
		~TempDirectory()
		{
			std::error_code error;
			std::filesystem::remove_all(path_, error);
		}
		TempDirectory(const TempDirectory&) = delete;
		TempDirectory& operator=(const TempDirectory&) = delete;

		const std::filesystem::path& Path() const { return path_; }

	private:
		std::filesystem::path path_;
	};

	inline void OpenDatabase(storage::C_DATABASE& _Database, const std::filesystem::path& _Path)
	{
		REQUIRE(_Database.Open(_Path.string()));
		storage::C_MIGRATION_RUNNER runner;
		runner.SetExistingDatabase(false, _Path.string());
		REQUIRE(runner.Run(_Database) == storage::E_MIGRATE_RESULT::Ok);
	}

	struct Store
	{
		Store() : repositories(database), drafts(database, repositories)
		{
			OpenDatabase(database, path());
		}

		std::filesystem::path path() const { return directory.Path() / "pynote.db"; }

		TempDirectory directory;
		storage::C_DATABASE database;
		storage::C_REPOSITORIES repositories;
		app::C_REPOSITORY_DRAFT_STORE drafts;
	};

	inline void Sql(storage::C_DATABASE& _Database, const char8_t* _pszSql)
	{
		INFO(_Database.LastError());
		REQUIRE(_Database.Execute(Utf8(_pszSql)));
	}

	inline int QueryRowCount(storage::C_DATABASE& _Database, const char* _pszSql)
	{
		sqlite3_stmt* pStatement = nullptr;
		REQUIRE(::sqlite3_prepare_v2(_Database.Handle(), _pszSql, -1, &pStatement, nullptr) == SQLITE_OK);
		int rows = 0;
		while (::sqlite3_step(pStatement) == SQLITE_ROW) { ++rows; }
		::sqlite3_finalize(pStatement);
		return rows;
	}

	inline domain::S_DOCUMENT CreateDocument(storage::C_REPOSITORIES& _Repositories,
		const std::string& _sId, const std::string& _sTitle, std::int64_t _nTimeUs)
	{
		const domain::S_DOCUMENT document{ _sId, _sTitle, _nTimeUs, _nTimeUs };
		REQUIRE(_Repositories.CreateDocument(document) == storage::E_REPO_RESULT::Ok);
		return document;
	}

	// 원본 시험의 _create_card: 번호마다 연산·카드·리비전·사건 ID 와 시각이 정해진다.
	inline domain::S_CARD CreateCard(storage::C_REPOSITORIES& _Repositories, int _nNumber,
		const std::string& _sBody, const std::string& _sTitle)
	{
		domain::S_DOCUMENT existing;
		if (_Repositories.GetDocument("document-1", &existing) != storage::E_REPO_RESULT::Ok) {
			(void)CreateDocument(_Repositories, "document-1", _sTitle, 1000);
		}
		domain::S_NEW_CAPTURE_OPERATION operation;
		operation.sId = "operation-" + std::to_string(_nNumber);
		operation.sDocumentId = "document-1";
		operation.nCreatedAtUs = 2000 + _nNumber;
		domain::S_NEW_CARD card;
		card.sId = "card-" + std::to_string(_nNumber);
		card.sRevisionId = "revision-" + std::to_string(_nNumber);
		card.sEventId = "event-" + std::to_string(_nNumber);
		card.nPositionKey = static_cast<std::int64_t>(_nNumber) * 1024;
		card.sBody = _sBody;
		card.nCreatedAtUs = 2000 + _nNumber;
		std::vector<domain::S_CARD> output;
		REQUIRE(_Repositories.CreateCards(operation, { card }, &output) == storage::E_REPO_RESULT::Ok);
		REQUIRE(output.size() == 1);
		return output.front();
	}

	inline domain::S_DRAFT MakeDraft(const std::string& _sId, const std::string& _sDocumentId,
		const std::optional<std::string>& _sCardId, const std::optional<std::string>& _sBaseRevisionId,
		const std::string& _sText, std::int64_t _nCursor, std::int64_t _nUpdatedAtUs)
	{
		domain::S_DRAFT draft;
		draft.sId = _sId;
		draft.sDocumentId = _sDocumentId;
		draft.sCardId = _sCardId;
		draft.eDraftKind = _sCardId ? domain::E_DRAFT_KIND::Edit : domain::E_DRAFT_KIND::New;
		draft.sBaseRevisionId = _sBaseRevisionId;
		draft.sDraftText = _sText;
		draft.sDraftHash = storage::TextHash(_sText);
		draft.nCursorPositionQchar = _nCursor;
		draft.nUpdatedAtUs = _nUpdatedAtUs;
		return draft;
	}

	inline std::optional<domain::S_DRAFT> StoredDraft(storage::C_REPOSITORIES& _Repositories,
		const std::string& _sId)
	{
		domain::S_DRAFT draft;
		const auto result = _Repositories.GetDraft(_sId, &draft);
		if (result == storage::E_REPO_RESULT::NotFound) { return std::nullopt; }
		REQUIRE(result == storage::E_REPO_RESULT::Ok);
		return draft;
	}

	inline domain::S_CARD StoredCard(storage::C_REPOSITORIES& _Repositories, const std::string& _sId)
	{
		domain::S_CARD card;
		REQUIRE(_Repositories.GetCard(_sId, &card) == storage::E_REPO_RESULT::Ok);
		return card;
	}

	inline std::vector<domain::S_CARD_REVISION> Revisions(storage::C_REPOSITORIES& _Repositories,
		const std::string& _sCardId)
	{
		std::vector<domain::S_CARD_REVISION> revisions;
		REQUIRE(_Repositories.ListRevisions(_sCardId, &revisions) == storage::E_REPO_RESULT::Ok);
		return revisions;
	}

	inline std::vector<domain::S_EDIT_EVENT> Events(storage::C_REPOSITORIES& _Repositories,
		const std::string& _sDocumentId)
	{
		std::vector<domain::S_EDIT_EVENT> events;
		REQUIRE(_Repositories.ListEvents(_sDocumentId, &events) == storage::E_REPO_RESULT::Ok);
		return events;
	}

	// 원본 QTimer(single shot) 자리. scheduler 명령만 받아 가상 시각으로 만료시킨다.
	class VirtualTimers
	{
	public:
		app::DraftSchedulerSink Sink()
		{
			return [this](const app::S_DRAFT_SCHEDULER_COMMAND& _Command) {
				commands.push_back(_Command);
				if (_Command.eAction == app::E_DRAFT_SCHEDULER_ACTION::Arm) {
					pending_[_Command.sDraftId] = { _Command.nGeneration, nowMs_ + _Command.nDelayMs };
				} else {
					const auto entry = pending_.find(_Command.sDraftId);
					if (entry != pending_.end() && entry->second.first == _Command.nGeneration) {
						pending_.erase(entry);
					}
				}
			};
		}

		void Advance(app::C_DRAFT_COORDINATOR& _Coordinator, std::int64_t _nMs)
		{
			const std::int64_t target = nowMs_ + _nMs;
			for (;;) {
				auto due = pending_.end();
				for (auto entry = pending_.begin(); entry != pending_.end(); ++entry) {
					if (entry->second.second <= target &&
						(due == pending_.end() || entry->second.second < due->second.second)) { due = entry; }
				}
				if (due == pending_.end()) { break; }
				const std::string draftId = due->first;
				const std::uint64_t generation = due->second.first;
				nowMs_ = due->second.second;
				pending_.erase(due);
				++fired;
				(void)_Coordinator.OnTimer(draftId, generation);
			}
			nowMs_ = target;
		}

		bool IsActive(const std::string& _sDraftId) const { return pending_.count(_sDraftId) != 0; }

		std::vector<app::S_DRAFT_SCHEDULER_COMMAND> commands;
		int fired{ 0 };

	private:
		std::map<std::string, std::pair<std::uint64_t, std::int64_t>> pending_;
		std::int64_t nowMs_{ 0 };
	};

	// prefix-1, prefix-2, ... (원본 _ids 생성기)
	inline app::DraftIdFactory Ids(std::string _sPrefix)
	{
		auto number = std::make_shared<int>(0);
		return [prefix = std::move(_sPrefix), number]() { return prefix + "-" + std::to_string(++*number); };
	}

	inline app::DraftIdFactory FixedId(std::string _sId)
	{
		return [id = std::move(_sId)]() { return id; };
	}

	struct LogLine
	{
		app::E_DRAFT_LOG_LEVEL level;
		std::string message;
	};

	struct Options
	{
		std::int64_t idleMs{ 2000 };
		app::DraftClock wall = [] { return std::int64_t{ 1 }; };
		app::DraftClock age = [] { return std::int64_t{ 1 }; };
		app::DraftClock performance = [] { return std::int64_t{ 0 }; };
		app::DraftIdFactory ids = Ids("draft");
		app::DraftTextHash hash = storage::TextHash;
		app::DraftSchedulerSink scheduler{};
		app::DraftProtectedSink protectedSink{};
		app::DraftFailedSink failed{};
		app::DraftEmergencyWriter emergency{};
	};

	inline std::unique_ptr<app::C_DRAFT_COORDINATOR> MakeCoordinator(app::I_DRAFT_STORE& _Store,
		Options _Options = {})
	{
		return std::make_unique<app::C_DRAFT_COORDINATOR>(_Store, _Options.idleMs, _Options.wall,
			_Options.age, _Options.performance, _Options.ids, _Options.hash, _Options.scheduler,
			_Options.protectedSink, _Options.failed, _Options.emergency);
	}

	inline std::string ReadFile(const std::filesystem::path& _Path)
	{
		std::ifstream input(_Path, std::ios::binary);
		REQUIRE(input.is_open());
		std::ostringstream buffer;
		buffer << input.rdbuf();
		return buffer.str();
	}
}
