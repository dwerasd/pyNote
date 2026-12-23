#include <catch_amalgamated.hpp>

#include "pynote/core/application/card_service.h"
#include "pynote/core/application/document_service.h"
#include "pynote/core/application/history_service.h"
#include "pynote/core/application/purge_service.h"
#include "pynote/core/domain/diffing.h"
#include "pynote/core/domain/paragraph_parser.h"
#include "pynote/core/storage/database.h"
#include "pynote/core/storage/repositories.h"
#include "pynote/platform/win32_import_support.h"

#include <sqlite3/sqlite3.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#pragma comment(lib, "NoteExCore")

// store 서비스 원본 대조의 네이티브 쪽 실행기다. 시드 디비와 호출 목록은
// tools/gates/capture_store_service_golden.py 가 만들고 비교도 그쪽이 한다.
//
// 태그 [.] 로 숨겨 두어 인자 없는 NoteExTests.exe 실행에서는 돌지 않는다.
// 호출 규약:
//   NOTEEX_STORE_PARITY_DIR=<작업 폴더> NoteExTests.exe "[store-parity]"
// 작업 폴더의 cases.txt 에 적힌 사례마다 seed.db 를 native.db 로 복사해 ops.txt 를 적용하고
// native.log 를 남긴다. 처리한 사례는 native_cases.txt 에 하나씩 덧붙인다.
// 기록 형식은 파이썬 하네스의 run_python 과 한 글자까지 같아야 한다.

namespace
{
	namespace app = pynote::core::application;
	namespace domain = pynote::core::domain;
	namespace storage = pynote::core::storage;

	constexpr std::int64_t CLOCK_BASE = 100LL * 24 * 60 * 60 * 1000000;
	constexpr std::int64_t CLOCK_STEP = 1000;
	// LastError 의 좁은 리터럴은 CP949 로 컴파일된다.
	constexpr unsigned int REASON_CODE_PAGE = 949;

	struct S_CASE_STATE
	{
		std::vector<std::string>   Log;
		int                        nClockCalls{ 0 };
		int                        nIdCalls{ 0 };
		std::optional<std::string> sRaceScript{};
		std::string                sDatabasePath;
	};

	struct S_CALL_RESULT
	{
		std::string              sBranch;
		std::vector<std::string> Body;
	};

	struct S_SERVICES
	{
		app::C_PURGE_SERVICE&    Purge;
		app::C_HISTORY_SERVICE&  History;
		app::C_DOCUMENT_SERVICE& Document;
		app::C_CARD_SERVICE&     Card;
	};

	std::string encode(std::string_view _sValue)
	{
		static constexpr char HEX[] = "0123456789ABCDEF";
		std::string sResult;
		sResult.reserve(_sValue.size());
		for (const char chRaw : _sValue)
		{
			const unsigned char ch = static_cast<unsigned char>(chRaw);
			const bool bSafe = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')
				|| ch == '_' || ch == '.' || ch == '-' || ch == '~';
			if (bSafe) { sResult.push_back(chRaw); continue; }
			sResult.push_back('%');
			sResult.push_back(HEX[ch >> 4]);
			sResult.push_back(HEX[ch & 0x0f]);
		}
		return(sResult);
	}

	int hex_digit(char _ch)
	{
		if (_ch >= '0' && _ch <= '9') { return(_ch - '0'); }
		if (_ch >= 'A' && _ch <= 'F') { return(_ch - 'A' + 10); }
		if (_ch >= 'a' && _ch <= 'f') { return(_ch - 'a' + 10); }
		throw std::runtime_error("bad percent escape");
	}

	std::string decode(std::string_view _sValue)
	{
		std::string sResult;
		sResult.reserve(_sValue.size());
		for (std::size_t i = 0; i < _sValue.size(); ++i)
		{
			if (_sValue[i] != '%') { sResult.push_back(_sValue[i]); continue; }
			if (i + 2 >= _sValue.size()) { throw std::runtime_error("short percent escape"); }
			sResult.push_back(static_cast<char>(hex_digit(_sValue[i + 1]) * 16 + hex_digit(_sValue[i + 2])));
			i += 2;
		}
		return(sResult);
	}

	std::string opt_text(const std::optional<std::string>& _sValue)
	{
		return(_sValue.has_value() ? "S:" + encode(*_sValue) : std::string("N"));
	}

	std::string opt_int(const std::optional<std::int64_t>& _nValue)
	{
		return(_nValue.has_value() ? std::to_string(*_nValue) : std::string("N"));
	}

	std::string opt_line_number(const std::optional<std::size_t>& _nValue)
	{
		return(_nValue.has_value() ? std::to_string(*_nValue) : std::string("N"));
	}

	std::string join(std::initializer_list<std::string> _Fields)
	{
		std::string sResult;
		bool bFirst = true;
		for (const std::string& sField : _Fields)
		{
			if (!bFirst) { sResult.push_back('\t'); }
			bFirst = false;
			sResult += sField;
		}
		return(sResult);
	}

	std::string card_line(const domain::S_CARD& _Card)
	{
		return(join({ "card", encode(_Card.sId), encode(_Card.sDocumentId), encode(_Card.sOperationId),
			std::to_string(_Card.nPositionKey), std::to_string(_Card.nCaptureSeq),
			std::to_string(_Card.nCreatedAtUs), std::to_string(_Card.nUpdatedAtUs),
			std::string(domain::ToText(_Card.eSource)), encode(_Card.sBody), encode(_Card.sBodyHash),
			opt_text(_Card.sCurrentRevisionId), opt_int(_Card.nDeletedAtUs) }));
	}

	std::string revision_line(const domain::S_CARD_REVISION& _Revision)
	{
		return(join({ "revision", encode(_Revision.sId), encode(_Revision.sCardId),
			std::to_string(_Revision.nEventSeq), opt_text(_Revision.sParentRevisionId),
			encode(_Revision.sBody), encode(_Revision.sBodyHash),
			std::string(domain::ToText(_Revision.eSource)), std::to_string(_Revision.nCreatedAtUs) }));
	}

	std::string event_line(const domain::S_EDIT_EVENT& _Event)
	{
		return(join({ "event", opt_int(_Event.nEventSeq), encode(_Event.sEventId), opt_text(_Event.sOperationId),
			encode(_Event.sDocumentId), opt_text(_Event.sCardId), std::string(domain::ToText(_Event.eEventType)),
			std::string(domain::ToText(_Event.eSource)), std::to_string(_Event.nOccurredAtUs),
			encode(_Event.sDetailsJson) }));
	}

	std::string document_line(const domain::S_DOCUMENT& _Document)
	{
		return(join({ "document", encode(_Document.sId), encode(_Document.sTitle),
			std::to_string(_Document.nCreatedAtUs), std::to_string(_Document.nUpdatedAtUs),
			opt_int(_Document.nArchivedAtUs), opt_int(_Document.nTrashedAtUs) }));
	}

	std::string name_of(app::E_PURGE_RESULT _eResult)
	{
		switch (_eResult)
		{
		case app::E_PURGE_RESULT::Ok:       return("Ok");
		case app::E_PURGE_RESULT::NotFound: return("NotFound");
		case app::E_PURGE_RESULT::Invalid:  return("Invalid");
		default:                            return("Failed");
		}
	}

	std::string name_of(app::E_HISTORY_RESULT _eResult)
	{
		switch (_eResult)
		{
		case app::E_HISTORY_RESULT::Ok:       return("Ok");
		case app::E_HISTORY_RESULT::NotFound: return("NotFound");
		case app::E_HISTORY_RESULT::Invalid:  return("Invalid");
		case app::E_HISTORY_RESULT::Conflict: return("Conflict");
		default:                              return("Failed");
		}
	}

	std::string name_of(app::E_DOCUMENT_RESULT _eResult)
	{
		switch (_eResult)
		{
		case app::E_DOCUMENT_RESULT::Ok:      return("Ok");
		case app::E_DOCUMENT_RESULT::Invalid: return("Invalid");
		default:                              return("Failed");
		}
	}

	std::string name_of(app::E_CARD_SERVICE_RESULT _eResult)
	{
		switch (_eResult)
		{
		case app::E_CARD_SERVICE_RESULT::Ok:       return("Ok");
		case app::E_CARD_SERVICE_RESULT::NotFound: return("NotFound");
		case app::E_CARD_SERVICE_RESULT::Invalid:  return("Invalid");
		case app::E_CARD_SERVICE_RESULT::Conflict: return("Conflict");
		default:                                   return("Failed");
		}
	}

	S_CALL_RESULT invoke_purge(S_SERVICES& _Services, const std::string& _sName, const std::vector<std::string>& _Args)
	{
		const std::int64_t nDays = std::stoll(_Args.at(1));
		app::S_PURGE_RESULT Purged{};
		const app::E_PURGE_RESULT eResult = _sName == "purge_card"
			? _Services.Purge.PurgeCard(_Args.at(0), nDays, &Purged)
			: _Services.Purge.PurgeDocument(_Args.at(0), nDays, &Purged);
		S_CALL_RESULT Out{ name_of(eResult), {} };
		if (eResult == app::E_PURGE_RESULT::Ok)
		{
			const bool bCard = Purged.eTargetKind == app::E_PURGE_TARGET_KIND::Card;
			Out.Body.push_back(join({ "purge", encode(Purged.sTargetId), bCard ? "card" : "document",
				std::to_string(Purged.nPurgedCardCount), std::to_string(Purged.nRedactedEventCount),
				std::to_string(Purged.nRedactedOperationCount) }));
		}
		return(Out);
	}

	S_CALL_RESULT invoke_diff(S_SERVICES& _Services, const std::vector<std::string>& _Args)
	{
		domain::S_TEXT_DIFF Diff;
		const app::E_HISTORY_RESULT eResult = _Services.History.DiffRevisions(_Args.at(0), _Args.at(1), &Diff);
		S_CALL_RESULT Out{ name_of(eResult), {} };
		if (eResult != app::E_HISTORY_RESULT::Ok) { return(Out); }
		Out.Body.push_back(join({ "diff", encode(Diff.sBefore), encode(Diff.sAfter), std::to_string(Diff.Lines.size()) }));
		for (const domain::S_LINE_DIFF& Line : Diff.Lines)
		{
			Out.Body.push_back(join({ "line", std::string(domain::ToText(Line.eTag)),
				opt_line_number(Line.nBeforeLineNumber), opt_line_number(Line.nAfterLineNumber),
				encode(Line.sBefore), encode(Line.sAfter), std::to_string(Line.Characters.size()) }));
			for (const domain::S_CHARACTER_DIFF& Character : Line.Characters)
			{
				Out.Body.push_back(join({ "char", std::string(domain::ToText(Character.eTag)),
					encode(Character.sBefore), encode(Character.sAfter) }));
			}
		}
		return(Out);
	}

	S_CALL_RESULT invoke_history(S_SERVICES& _Services, const std::string& _sName, const std::vector<std::string>& _Args)
	{
		if (_sName == "history_restore")
		{
			app::S_RESTORE_RESULT Restored{};
			const auto eResult = _Services.History.Restore(_Args.at(0), _Args.at(1), &Restored);
			S_CALL_RESULT Out{ name_of(eResult), {} };
			if (eResult == app::E_HISTORY_RESULT::Ok)
			{
				Out.Body = { card_line(Restored.Card), event_line(Restored.Event), revision_line(Restored.Revision) };
			}
			return(Out);
		}
		if (_sName == "history_list_revisions")
		{
			std::vector<domain::S_CARD_REVISION> Revisions;
			const auto eResult = _Services.History.ListCardRevisions(_Args.at(0), &Revisions);
			S_CALL_RESULT Out{ name_of(eResult), {} };
			if (eResult == app::E_HISTORY_RESULT::Ok)
			{
				Out.Body.push_back(join({ "count", std::to_string(Revisions.size()) }));
				for (const auto& Revision : Revisions) { Out.Body.push_back(revision_line(Revision)); }
			}
			return(Out);
		}
		if (_sName == "history_list_events")
		{
			std::vector<domain::S_EDIT_EVENT> Events;
			const auto eResult = _Services.History.ListDocumentEvents(_Args.at(0), &Events);
			S_CALL_RESULT Out{ name_of(eResult), {} };
			if (eResult == app::E_HISTORY_RESULT::Ok)
			{
				Out.Body.push_back(join({ "count", std::to_string(Events.size()) }));
				for (const auto& Event : Events) { Out.Body.push_back(event_line(Event)); }
			}
			return(Out);
		}
		if (_sName == "history_get_revision")
		{
			domain::S_CARD_REVISION Revision{};
			const auto eResult = _Services.History.GetRevision(_Args.at(0), &Revision);
			S_CALL_RESULT Out{ name_of(eResult), {} };
			if (eResult == app::E_HISTORY_RESULT::Ok) { Out.Body.push_back(revision_line(Revision)); }
			return(Out);
		}
		if (_sName == "history_diff") { return(invoke_diff(_Services, _Args)); }
		if (_sName == "history_assert")
		{
			return(S_CALL_RESULT{ name_of(_Services.History.AssertCardRevisionInvariant(_Args.at(0))), {} });
		}
		throw std::runtime_error("unknown history call: " + _sName);
	}

	S_CALL_RESULT invoke_document(S_SERVICES& _Services, const std::string& _sName, const std::vector<std::string>& _Args)
	{
		if (_sName == "document_next_title")
		{
			std::string sTitle;
			const auto eResult = _Services.Document.NextDefaultTitle(&sTitle);
			S_CALL_RESULT Out{ name_of(eResult), {} };
			if (eResult == app::E_DOCUMENT_RESULT::Ok) { Out.Body.push_back(join({ "title", encode(sTitle) })); }
			return(Out);
		}
		const std::optional<std::string> sTitle = _Args.at(0) == "1"
			? std::optional<std::string>(_Args.at(1))
			: std::nullopt;
		domain::S_DOCUMENT Document{};
		const auto eResult = _Services.Document.CreateDocument(sTitle, &Document);
		S_CALL_RESULT Out{ name_of(eResult), {} };
		if (eResult == app::E_DOCUMENT_RESULT::Ok) { Out.Body.push_back(document_line(Document)); }
		return(Out);
	}

	S_CALL_RESULT invoke_card(S_SERVICES& _Services, const std::string& _sName, const std::vector<std::string>& _Args)
	{
		domain::S_CARD Card{};
		app::E_CARD_SERVICE_RESULT eResult = app::E_CARD_SERVICE_RESULT::Failed;
		if (_sName == "card_restore")
		{
			eResult = _Services.Card.RestoreCard(_Args.at(0), &Card);
		}
		else if (_sName == "card_move")
		{
			const std::optional<std::string> sBefore = _Args.at(1) == "1"
				? std::optional<std::string>(_Args.at(2))
				: std::nullopt;
			eResult = _Services.Card.MoveCard(_Args.at(0), sBefore, &Card);
		}
		else if (_sName == "card_soft_delete")
		{
			const std::optional<std::string> sExpected = _Args.at(1) == "1"
				? std::optional<std::string>(_Args.at(2))
				: std::nullopt;
			eResult = _Services.Card.SoftDelete(_Args.at(0), sExpected, _Args.at(3) == "1", std::nullopt, &Card);
		}
		else
		{
			throw std::runtime_error("unknown card call: " + _sName);
		}
		S_CALL_RESULT Out{ name_of(eResult), {} };
		if (eResult == app::E_CARD_SERVICE_RESULT::Ok) { Out.Body.push_back(card_line(Card)); }
		return(Out);
	}

	S_CALL_RESULT invoke(S_SERVICES& _Services, const std::string& _sName, const std::vector<std::string>& _Args)
	{
		if (_sName.starts_with("purge_")) { return(invoke_purge(_Services, _sName, _Args)); }
		if (_sName.starts_with("history_")) { return(invoke_history(_Services, _sName, _Args)); }
		if (_sName.starts_with("document_")) { return(invoke_document(_Services, _sName, _Args)); }
		return(invoke_card(_Services, _sName, _Args));
	}

	std::string reason_utf8(const std::string& _sRaw)
	{
		return(pynote::platform::DecodeWindowsCodePage(
			std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(_sRaw.data()), _sRaw.size()),
			REASON_CODE_PAGE));
	}

	std::string to_utf8(const std::filesystem::path& _Path)
	{
		const std::u8string u8Path = _Path.u8string();
		return(std::string(reinterpret_cast<const char*>(u8Path.c_str()), u8Path.size()));
	}

	std::filesystem::path work_directory()
	{
		char*             pszEnv     = nullptr;
		std::size_t       nEnvSize   = 0;
		const auto        nEnvResult = ::_dupenv_s(&pszEnv, &nEnvSize, "NOTEEX_STORE_PARITY_DIR");
		const std::unique_ptr<char, void(*)(void*)> EnvGuard(pszEnv, &std::free);

		INFO("NOTEEX_STORE_PARITY_DIR 환경변수에 작업 폴더를 지정해야 한다.");
		REQUIRE(nEnvResult == 0);
		REQUIRE(pszEnv != nullptr);
		REQUIRE(pszEnv[0] != '\0');

		return(std::filesystem::path(pszEnv));
	}

	std::string read_bytes(const std::filesystem::path& _Path)
	{
		std::ifstream Input(_Path, std::ios::binary);
		REQUIRE(Input.is_open());
		return(std::string(std::istreambuf_iterator<char>(Input), std::istreambuf_iterator<char>()));
	}

	std::vector<std::string> split(const std::string& _sText, char _chSeparator)
	{
		std::vector<std::string> Parts;
		std::size_t nStart = 0;
		for (;;)
		{
			const std::size_t nEnd = _sText.find(_chSeparator, nStart);
			if (nEnd == std::string::npos) { Parts.push_back(_sText.substr(nStart)); return(Parts); }
			Parts.push_back(_sText.substr(nStart, nEnd - nStart));
			nStart = nEnd + 1;
		}
	}

	std::vector<std::string> read_lines(const std::filesystem::path& _Path)
	{
		std::vector<std::string> Lines = split(read_bytes(_Path), '\n');
		for (std::string& sLine : Lines)
		{
			if (!sLine.empty() && sLine.back() == '\r') { sLine.pop_back(); }
		}
		while (!Lines.empty() && Lines.back().empty()) { Lines.pop_back(); }
		return(Lines);
	}

	// 경쟁하는 다른 앱을 흉내 낸다. 둘째 연결로 스크립트를 실행해 커밋한 뒤 돌아온다.
	// 실패는 예외 대신 기록에 남겨 대조에서 드러나게 한다(서비스 안에서 불리는 자리다).
	void run_race(const std::string& _sDatabasePath, const std::string& _sScript, std::vector<std::string>* _pLog)
	{
		sqlite3* pHandle = nullptr;
		if (::sqlite3_open_v2(_sDatabasePath.c_str(), &pHandle, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK)
		{
			_pLog->push_back("race_error\topen");
			::sqlite3_close(pHandle);
			return;
		}
		::sqlite3_busy_timeout(pHandle, 5000);
		if (::sqlite3_exec(pHandle, "PRAGMA foreign_keys = ON", nullptr, nullptr, nullptr) != SQLITE_OK
			|| ::sqlite3_exec(pHandle, _sScript.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK)
		{
			_pLog->push_back(join({ "race_error", encode(::sqlite3_errmsg(pHandle)) }));
		}
		::sqlite3_close(pHandle);
	}

	void run_calls(storage::C_DATABASE& _Database, S_SERVICES& _Services,
		const std::vector<std::string>& _Ops, S_CASE_STATE* _pState)
	{
		for (std::size_t nIndex = 0; nIndex < _Ops.size(); ++nIndex)
		{
			const std::vector<std::string> Fields = split(_Ops[nIndex], '\t');
			REQUIRE(Fields.size() >= 2);
			const std::string& sName = Fields[0];
			const bool bNested = Fields[1] == "1";

			_pState->Log.push_back(join({ "call", std::to_string(nIndex), sName }));
			if (bNested) { REQUIRE(_Database.Execute("BEGIN IMMEDIATE")); }
			_Database.SetLastError(std::string());

			S_CALL_RESULT Result;
			try
			{
				std::vector<std::string> Args;
				for (std::size_t i = 2; i < Fields.size(); ++i) { Args.push_back(decode(Fields[i])); }
				Result = invoke(_Services, sName, Args);
			}
			catch (const std::exception& _Error)
			{
				Result = S_CALL_RESULT{ "Exception", {} };
				_Database.SetLastError(_Error.what());
			}

			_pState->Log.push_back(join({ "result", Result.sBranch }));
			if (Result.sBranch != "Ok")
			{
				_pState->Log.push_back("reason=" + encode(reason_utf8(_Database.LastError())));
			}
			else
			{
				for (std::string& sLine : Result.Body) { _pState->Log.push_back(std::move(sLine)); }
			}
			if (bNested && ::sqlite3_get_autocommit(_Database.Handle()) == 0)
			{
				REQUIRE(_Database.Execute("ROLLBACK"));
			}
		}
		_pState->Log.push_back(join({ "end", std::to_string(_Ops.size()) }));
	}

	void run_case(const std::filesystem::path& _CaseDirectory)
	{
		const std::filesystem::path SeedPath   = _CaseDirectory / "seed.db";
		const std::filesystem::path NativePath = _CaseDirectory / "native.db";
		const std::filesystem::path RacePath   = _CaseDirectory / "race.sql";

		// 이전 실행이 남긴 본체와 WAL/SHM 을 지우고 시드 사본에서 시작한다.
		std::error_code ec;
		std::filesystem::remove(NativePath, ec);
		std::filesystem::remove(NativePath.string() + "-wal", ec);
		std::filesystem::remove(NativePath.string() + "-shm", ec);
		REQUIRE(std::filesystem::copy_file(SeedPath, NativePath));

		S_CASE_STATE State;
		State.sDatabasePath = to_utf8(NativePath);
		if (std::filesystem::exists(RacePath)) { State.sRaceScript = read_bytes(RacePath); }

		const std::function<std::int64_t()> Clock = [&State]() -> std::int64_t
		{
			++State.nClockCalls;
			State.Log.push_back("clock " + std::to_string(State.nClockCalls));
			if (State.nClockCalls == 1 && State.sRaceScript.has_value())
			{
				run_race(State.sDatabasePath, *State.sRaceScript, &State.Log);
			}
			return(CLOCK_BASE + State.nClockCalls * CLOCK_STEP);
		};
		const std::function<std::string()> Ids = [&State]() -> std::string
		{
			++State.nIdCalls;
			State.Log.push_back("id " + std::to_string(State.nIdCalls));
			return("gen-" + std::to_string(State.nIdCalls));
		};

		const std::vector<std::string> Ops = read_lines(_CaseDirectory / "ops.txt");
		REQUIRE_FALSE(Ops.empty());

		storage::C_DATABASE Database;
		REQUIRE(Database.Open(State.sDatabasePath));
		{
			storage::C_REPOSITORIES       Repositories(Database);
			const domain::C_PARAGRAPH_PARSER Parser;
			app::C_PURGE_SERVICE          Purge(Database, Repositories, Clock);
			app::C_HISTORY_SERVICE        History(Database, Repositories, Clock, Ids);
			app::C_DOCUMENT_SERVICE       Document(Database, Repositories, Clock, Ids);
			app::C_CARD_SERVICE           Card(Database, Repositories, Parser, Clock, Ids);
			S_SERVICES                    Services{ Purge, History, Document, Card };
			run_calls(Database, Services, Ops, &State);
		}
		Database.Close();

		std::ofstream Output(_CaseDirectory / "native.log", std::ios::binary | std::ios::trunc);
		REQUIRE(Output.is_open());
		for (const std::string& sLine : State.Log) { Output << sLine << '\n'; }
		Output.close();
		REQUIRE(Output.good());
	}
}

// 대응 원본: src/pynote/application/{purge_service,history_service,document_service,card_service}.py.
// 이 TEST_CASE 는 원본 대조용 실행기라 대응하는 파이썬 시험이 없다 - 산출의 대조는
// tools/gates/capture_store_service_golden.py 가 한다. pytest node ID 는 존재하지 않는다.
TEST_CASE("store 서비스 대조용 네이티브 결과를 만든다", "[.][store-parity]")
{
	const std::filesystem::path    Work  = work_directory();
	const std::vector<std::string> Cases = read_lines(Work / "cases.txt");
	REQUIRE_FALSE(Cases.empty());

	std::ofstream Done(Work / "native_cases.txt", std::ios::binary | std::ios::trunc);
	REQUIRE(Done.is_open());
	for (const std::string& sCase : Cases)
	{
		INFO("사례: " << sCase);
		run_case(Work / sCase);
		Done << sCase << '\n';
		Done.flush();
		REQUIRE(Done.good());
	}
}
