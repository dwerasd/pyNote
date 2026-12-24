#include <catch_amalgamated.hpp>

#include "pynote/core/text/json_value.h"

#include <string>

#pragma comment(lib, "NoteExCore")

// 기대값은 전부 CPython 3.13 의 json.loads + json.dumps(ensure_ascii=False) 실행 출력이다.

namespace
{
	namespace text = pynote::core::text;

	std::string u8s(const char8_t* _pszText) { return std::string(reinterpret_cast<const char*>(_pszText)); }

	struct S_CASE
	{
		const char8_t* pszInput;
		const char8_t* pszCompact;
		const char8_t* pszDefault;
	};
}

// 대응 원본: tests/integration/test_purge_service.py::test_purge_split_parent_preserves_and_redacts_shared_event
TEST_CASE("JSON 해석과 출력은 CPython 과 같은 바이트를 낸다", "[W1-STORE][core][text][json]")
{
	const S_CASE Cases[] = {
		{ u8"{\"a\":1,\"b\":[1,2.5,true,false,null],\"c\":\"x\"}",
		  u8"{\"a\":1,\"b\":[1,2.5,true,false,null],\"c\":\"x\"}",
		  u8"{\"a\": 1, \"b\": [1, 2.5, true, false, null], \"c\": \"x\"}" },
		{ u8"{\"a\":1,\"b\":2,\"a\":{\"z\":[],\"y\":{}}}",
		  u8"{\"a\":{\"z\":[],\"y\":{}},\"b\":2}",
		  u8"{\"a\": {\"z\": [], \"y\": {}}, \"b\": 2}" },
		{ u8" \011\015\012[ {  } , [ ] ]\012 ",
		  u8"[{},[]]",
		  u8"[{}, []]" },
		{ u8"[0,-0,-5,12345678901234567890123456789]",
		  u8"[0,0,-5,12345678901234567890123456789]",
		  u8"[0, 0, -5, 12345678901234567890123456789]" },
		{ u8"[1.50,100.0,1E+2,-0.0,0e0,1e15,1e16,1.5e-7,0.0001,0.00001,123456789012345678.0]",
		  u8"[1.5,100.0,100.0,-0.0,0.0,1000000000000000.0,1e+16,1.5e-07,0.0001,1e-05,1.2345678901234568e+17]",
		  u8"[1.5, 100.0, 100.0, -0.0, 0.0, 1000000000000000.0, 1e+16, 1.5e-07, 0.0001, 1e-05, 1.2345678901234568e+17]" },
		{ u8"[0.1,3.141592653589793,1.7976931348623157e308,2.2250738585072014e-308,5e-324,4.9e-324,1e-310]",
		  u8"[0.1,3.141592653589793,1.7976931348623157e+308,2.2250738585072014e-308,5e-324,5e-324,1e-310]",
		  u8"[0.1, 3.141592653589793, 1.7976931348623157e+308, 2.2250738585072014e-308, 5e-324, 5e-324, 1e-310]" },
		{ u8"[1e400,-1e400,1e-400,-1e-400,0.0000000001e400,100000e-400,1e99999999999999999999]",
		  u8"[Infinity,-Infinity,0.0,-0.0,Infinity,0.0,Infinity]",
		  u8"[Infinity, -Infinity, 0.0, -0.0, Infinity, 0.0, Infinity]" },
		{ u8"[NaN,Infinity,-Infinity]",
		  u8"[NaN,Infinity,-Infinity]",
		  u8"[NaN, Infinity, -Infinity]" },
		{ u8"\"\\u0000\\u001f\\b\\f\\n\\r\\t\\\"\\\\\\/\"",
		  u8"\"\\u0000\\u001f\\b\\f\\n\\r\\t\\\"\\\\/\"",
		  u8"\"\\u0000\\u001f\\b\\f\\n\\r\\t\\\"\\\\/\"" },
		{ u8"\"\\u007f\\u00e9\\uac00\\ud83d\\ude00\\u2028\\uFFFF\"",
		  u8"\"\177\u00E9가\U0001F600\u2028\uFFFF\"",
		  u8"\"\177\u00E9가\U0001F600\u2028\uFFFF\"" },
		{ u8"\"한글 \u00B7 \u2028 \177 \U0001F600\"",
		  u8"\"한글 \u00B7 \u2028 \177 \U0001F600\"",
		  u8"\"한글 \u00B7 \u2028 \177 \U0001F600\"" },
		{ u8"{\"\\u0041\":\"A\",\"A\":\"B\"}",
		  u8"{\"A\":\"B\"}",
		  u8"{\"A\": \"B\"}" },
		{ u8"[[[1],{\"x\":{\"y\":[null]}}]]",
		  u8"[[[1],{\"x\":{\"y\":[null]}}]]",
		  u8"[[[1], {\"x\": {\"y\": [null]}}]]" },
		{ u8"-7.25E-3",
		  u8"-0.00725",
		  u8"-0.00725" },
		{ u8"true",
		  u8"true",
		  u8"true" },
	};

	for (const S_CASE& Case : Cases)
	{
		const std::string input = u8s(Case.pszInput);
		CAPTURE(input);
		text::S_JSON_VALUE value;
		REQUIRE(text::JsonParse(input, &value));
		CHECK(text::JsonDump(value, text::E_JSON_STYLE::Compact) == u8s(Case.pszCompact));
		CHECK(text::JsonDump(value, text::E_JSON_STYLE::Default) == u8s(Case.pszDefault));
	}
}

// 대응 원본: tests/integration/test_repositories.py::test_document_crud
TEST_CASE("CPython 이 거절하는 JSON 은 해석 실패이고 출력값을 건드리지 않는다", "[W1-STORE][core][text][json]")
{
	const char8_t* const Cases[] = {
		u8"", u8" ", u8"01", u8"[01]", u8"-01", u8"1.", u8"[1.]", u8".5", u8"+1", u8"--1", u8"-", u8"1e", u8"1e+",
		u8"{\"a\":1,}", u8"[1,]", u8"[1 2]", u8"\"a", u8"\"\011\"", u8"\"\001\"", u8"tru", u8"nul", u8"1 2",
		u8"{a:1}", u8"'x'", u8"\0131", u8"\014[]", u8"\uFEFF{}", u8"-NaN", u8"\"\\x\"", u8"\"\\u12\"",
		u8"{\"a\" 1}", u8"{1:2}", u8"[1]]",
	};
	for (const char8_t* pszInput : Cases)
	{
		const std::string input = u8s(pszInput);
		CAPTURE(input);
		text::S_JSON_VALUE value = text::JsonString("keep");
		CHECK_FALSE(text::JsonParse(input, &value));
		CHECK(value.sText == "keep");
	}
}

// 대응 원본: tests/integration/test_purge_service.py::test_card_purge_redacts_shared_operation_and_never_reuses_sequences
TEST_CASE("정수 자릿수와 중첩 깊이 한계를 지킨다", "[W1-STORE][core][text][json]")
{
	text::S_JSON_VALUE value;
	// CPython 은 4300 자리까지 받고 4301 자리를 ValueError 로 거절한다.
	REQUIRE(text::JsonParse(std::string(4300, '1'), &value));
	CHECK(value.eKind == text::E_JSON_KIND::Integer);
	CHECK(value.sText == std::string(4300, '1'));
	CHECK(text::JsonParse("-" + std::string(4300, '1'), &value));
	CHECK_FALSE(text::JsonParse(std::string(4301, '1'), &value));

	// 아래 둘은 원본과 다른 의도한 한계다(기존 해석기와 같다).
	CHECK(text::JsonParse(std::string(1001, '[') + std::string(1001, ']'), &value));
	CHECK_FALSE(text::JsonParse(std::string(1002, '[') + std::string(1002, ']'), &value));
	CHECK_FALSE(text::JsonParse("\"\\ud800\"", &value));
	CHECK_FALSE(text::JsonParse("\"\\udc00\"", &value));
	CHECK_FALSE(text::JsonParse("\"\\ud800\\u0041\"", &value));
}

// 대응 원본: tests/integration/test_purge_service.py::test_card_purge_redacts_shared_operation_and_never_reuses_sequences
TEST_CASE("객체 대입은 기존 키 자리를 지키고 새 키를 끝에 붙인다", "[W1-STORE][core][text][json]")
{
	text::S_JSON_VALUE value;
	REQUIRE(text::JsonParse("{\"a\":1,\"b\":2}", &value));
	value.Set("a", text::JsonBool(true));
	value.Set("c", text::JsonInteger(-9223372036854775807LL - 1));
	value.Set("d", text::JsonString("x"));
	CHECK(text::JsonDump(value, text::E_JSON_STYLE::Compact)
		== "{\"a\":true,\"b\":2,\"c\":-9223372036854775808,\"d\":\"x\"}");
	REQUIRE(value.Find("b") != nullptr);
	CHECK(value.Find("b")->sText == "2");
	CHECK(value.Find("z") == nullptr);
}
