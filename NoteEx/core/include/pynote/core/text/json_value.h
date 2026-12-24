#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// core 계층. Win32/ATL/WTL/COM/DirectX 헤더를 포함하지 않는다(tools/gates 격리 게이트가 강제).

namespace pynote::core::text
{
	// 파이썬 json 모듈의 해석(json.loads)·출력(json.dumps(ensure_ascii=False)) 이식이다.
	enum class E_JSON_KIND { Null, Bool, Integer, Float, String, Array, Object };

	struct S_JSON_VALUE
	{
		E_JSON_KIND                                       eKind{ E_JSON_KIND::Null };
		bool                                              bValue{ false };
		std::string                                       sText;    // String: 해석된 UTF-8. Integer/Float: 파이썬이 다시 출력할 표기.
		std::vector<S_JSON_VALUE>                         Items;    // Array
		std::vector<std::pair<std::string, S_JSON_VALUE>> Members;  // Object, 삽입 순서

		const S_JSON_VALUE* Find(std::string_view _sKey) const noexcept;
		void                Set(std::string _sKey, S_JSON_VALUE _Value); // dict 대입: 기존 키면 제자리 교체, 없으면 끝에 추가
	};

	enum class E_JSON_STYLE { Compact /* (",", ":") */, Default /* (", ", ": ") */ };

	bool        JsonParse(const std::string& _sText, S_JSON_VALUE* _pOut);
	std::string JsonDump(const S_JSON_VALUE& _Value, E_JSON_STYLE _eStyle);
	S_JSON_VALUE JsonString(std::string _sValue);
	S_JSON_VALUE JsonInteger(std::int64_t _nValue);
	S_JSON_VALUE JsonBool(bool _bValue);
}
