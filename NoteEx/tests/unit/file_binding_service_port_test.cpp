#include <catch_amalgamated.hpp>

#include "pynote/core/application/file_binding_service.h"
#include "pynote/platform/win32_file_binding_support.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#pragma comment(lib, "NoteExCore")

// 파이썬 원본 tests/unit/test_file_binding_service.py 의 시험 이식이다.

namespace
{
	namespace application = pynote::core::application;
	namespace domain      = pynote::core::domain;

	using Bytes = std::vector<std::uint8_t>;

	// 좁은 리터럴은 이 기계에서 CP949 로 컴파일되므로 한국어 본문은 u8 로 쓴다.
	std::string u8s(const char8_t* _pszText)
	{
		return(std::string(reinterpret_cast<const char*>(_pszText)));
	}

	application::StrictLegacyDecoder ansi_decoder()
	{
		return([](std::span<const std::uint8_t> _Bytes, std::string* _psOut)
		{
			return(pynote::platform::DecodeSystemAnsiStrict(_Bytes, _psOut));
		});
	}

	application::LegacyEncoder ansi_encoder()
	{
		return([](std::string_view _sText, Bytes* _pOut)
		{
			return(pynote::platform::EncodeSystemAnsiStrict(_sText, _pOut));
		});
	}

	// 원본 data.decode("utf-8") 의 성패다.
	bool is_valid_utf8(const Bytes& _Bytes)
	{
		return(::MultiByteToWideChar(
			CP_UTF8, MB_ERR_INVALID_CHARS,
			reinterpret_cast<const char*>(_Bytes.data()), static_cast<int>(_Bytes.size()),
			nullptr, 0) > 0);
	}

	// 원본 binding 도우미. trailing_newline 의 기본값은 True 다.
	domain::S_FILE_BINDING binding(const std::string& _sEncoding, bool _bBom)
	{
		domain::S_FILE_BINDING Binding;
		Binding.sCardId          = "card-1";
		Binding.sPath            = "C:\\notes\\sample.txt";
		Binding.sPathKey         = "c:\\notes\\sample.txt";
		Binding.sEncoding        = _sEncoding;
		Binding.bBom             = _bBom;
		Binding.eNewline         = domain::E_NEWLINE_KIND::Lf;
		Binding.bTrailingNewline = true;
		Binding.nBoundAtUs       = 1000;
		return(Binding);
	}
}

// 대응 원본: tests/unit/test_file_binding_service.py::test_ansi_fixture_is_not_valid_utf8_so_the_fallback_is_exercised
TEST_CASE("PLAN-W2-9001 ansi fixture is not valid utf8 so the fallback is exercised", "[store][storage][PLAN-W2-9001]")
{
	// 원본 GOLDEN_BODY 다.
	const std::string sBody = u8s(u8"첫 줄 한글\n두 번째 줄 ASCII\n세 번째");
	Bytes             Data;
	REQUIRE(pynote::platform::EncodeSystemAnsiStrict(sBody, &Data));

	REQUIRE_FALSE(is_valid_utf8(Data));
	application::S_DETECTED_TEXT Detected;
	REQUIRE(application::DetectText(Data, ansi_decoder(), &Detected));
	REQUIRE(Detected.sEncoding == std::string(application::ANSI_ENCODING));
}

// 대응 원본: tests/unit/test_file_binding_service.py::test_render_rejects_a_bom_on_an_encoding_that_has_none
TEST_CASE("PLAN-W2-9002 render rejects a bom on an encoding that has none", "[store][storage][PLAN-W2-9002]")
{
	const std::string sText = u8s(u8"본문");
	Bytes             Out;

	// 원본 값(cp949)이다. 원본은 BOM 때문에 거절하지만 이식본은 cp949 라는 이름 자체를 거절하므로
	// 이 줄은 BOM 규칙의 증거가 아니다. BOM 규칙은 아래 mbcs 두 줄만 증명한다.
	REQUIRE_FALSE(application::RenderBytes(sText, binding("cp949", true), ansi_encoder(), &Out));

	// 이식본의 ANSI 철자(mbcs)로는 BOM 만 다를 때 성패가 갈리므로 거절 사유가 BOM 임이 드러난다.
	REQUIRE(application::RenderBytes(sText, binding("mbcs", false), ansi_encoder(), &Out));
	REQUIRE_FALSE(application::RenderBytes(sText, binding("mbcs", true), ansi_encoder(), &Out));
}
