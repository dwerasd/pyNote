#include "pynote/core/text/json_value.h"

#include <charconv>
#include <cmath>
#include <cstddef>
#include <limits>
#include <system_error>

namespace
{
	using pynote::core::text::E_JSON_KIND;
	using pynote::core::text::E_JSON_STYLE;
	using pynote::core::text::S_JSON_VALUE;

	bool is_digit(char _ch) { return(_ch >= '0' && _ch <= '9'); }

	// 파이썬 float.__repr__. 최단 왕복 자릿수에 십진 지수 e 가 -4 <= e < 16 이면 고정 표기다.
	std::string float_repr(double _dValue)
	{
		if (std::isnan(_dValue)) { return("NaN"); }
		if (std::isinf(_dValue)) { return(_dValue > 0 ? "Infinity" : "-Infinity"); }

		char Buffer[64] = {};
		const auto Converted = std::to_chars(Buffer, Buffer + sizeof(Buffer), _dValue, std::chars_format::scientific);
		const std::string_view sScientific(Buffer, static_cast<std::size_t>(Converted.ptr - Buffer));

		std::size_t nPos = 0;
		std::string sResult;
		if (sScientific[nPos] == '-') { sResult.push_back('-'); ++nPos; }

		std::string sDigits;
		for (; sScientific[nPos] != 'e'; ++nPos)
		{
			if (sScientific[nPos] != '.') { sDigits.push_back(sScientific[nPos]); }
		}
		++nPos;
		const bool bNegativeExponent = (sScientific[nPos] == '-');
		++nPos;
		int nExponent = 0;
		for (; nPos < sScientific.size(); ++nPos) { nExponent = nExponent * 10 + (sScientific[nPos] - '0'); }
		if (bNegativeExponent) { nExponent = -nExponent; }

		if (nExponent >= -4 && nExponent < 16)
		{
			if (nExponent < 0)
			{
				sResult.append("0.");
				sResult.append(static_cast<std::size_t>(-nExponent - 1), '0');
				sResult.append(sDigits);
				return(sResult);
			}
			const std::size_t nPoint = static_cast<std::size_t>(nExponent) + 1;
			if (sDigits.size() <= nPoint)
			{
				sResult.append(sDigits);
				sResult.append(nPoint - sDigits.size(), '0');
				sResult.append(".0");
			}
			else
			{
				sResult.append(sDigits, 0, nPoint);
				sResult.push_back('.');
				sResult.append(sDigits, nPoint);
			}
			return(sResult);
		}

		sResult.push_back(sDigits[0]);
		if (sDigits.size() > 1)
		{
			sResult.push_back('.');
			sResult.append(sDigits, 1);
		}
		sResult.push_back('e');
		sResult.push_back(nExponent < 0 ? '-' : '+');
		const int nMagnitude = nExponent < 0 ? -nExponent : nExponent;
		if (nMagnitude < 10) { sResult.push_back('0'); }
		sResult.append(std::to_string(nMagnitude));
		return(sResult);
	}

	// from_chars 는 범위를 벗어나면 값을 돌려주지 않는다. 파이썬 float() 처럼 넘침은 무한대,
	// 밑넘침은 0 으로 접으려면 문자열에서 크기의 방향을 직접 가려야 한다.
	bool overflows(std::string_view _sNumber)
	{
		std::size_t nPos = (!_sNumber.empty() && _sNumber[0] == '-') ? 1 : 0;
		long long nIntegerDigits = 0;
		long long nFirstNonZero  = -1;
		long long nIndex         = 0;
		bool      bFraction      = false;
		for (; nPos < _sNumber.size() && _sNumber[nPos] != 'e' && _sNumber[nPos] != 'E'; ++nPos)
		{
			if (_sNumber[nPos] == '.') { bFraction = true; continue; }
			if (!bFraction) { ++nIntegerDigits; }
			if (nFirstNonZero < 0 && _sNumber[nPos] != '0') { nFirstNonZero = nIndex; }
			++nIndex;
		}

		long long nExponent = 0;
		bool      bNegative = false;
		if (nPos < _sNumber.size())
		{
			++nPos;
			if (_sNumber[nPos] == '+' || _sNumber[nPos] == '-') { bNegative = (_sNumber[nPos] == '-'); ++nPos; }
			for (; nPos < _sNumber.size(); ++nPos)
			{
				if (nExponent < 1000000000000LL) { nExponent = nExponent * 10 + (_sNumber[nPos] - '0'); }
			}
		}
		return((bNegative ? -nExponent : nExponent) + nIntegerDigits - 1 - nFirstNonZero > 0);
	}

	// CEILING: 중첩 깊이 1000 을 넘거나 짝 없는 대행 코드가 있으면 해석 실패다. 원본은 약 2500 겹까지
	// 받은 뒤 RecursionError 를 올리고 짝 없는 대행 코드도 받는다(UTF-8 std::string 으로는 표현 불가).
	class C_JSON_PARSER
	{
	public:
		explicit C_JSON_PARSER(const std::string& _sText)
			: m_sText(_sText)
		{
		}

		bool ParseDocument(S_JSON_VALUE* _pValue)
		{
			this->skip_whitespace_();
			if (!this->parse_value_(_pValue, 0)) { return(false); }
			this->skip_whitespace_();
			return(m_nPos == m_sText.size());
		}

	private:
		static const int         MAX_DEPTH = 1000;
		static const std::size_t MAX_INTEGER_DIGITS = 4300;

		void skip_whitespace_()
		{
			while (m_nPos < m_sText.size())
			{
				const char ch = m_sText[m_nPos];
				if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') { ++m_nPos; }
				else { break; }
			}
		}

		bool match_literal_(const char* _pszText)
		{
			const std::size_t nLength = std::char_traits<char>::length(_pszText);
			if (m_sText.compare(m_nPos, nLength, _pszText) != 0) { return(false); }
			m_nPos += nLength;
			return(true);
		}

		bool parse_value_(S_JSON_VALUE* _pValue, int _nDepth)
		{
			if (_nDepth > MAX_DEPTH) { return(false); }
			if (m_nPos >= m_sText.size()) { return(false); }

			const char ch = m_sText[m_nPos];
			if (ch == '"')
			{
				_pValue->eKind = E_JSON_KIND::String;
				return(this->parse_string_(&_pValue->sText));
			}
			if (ch == '[') { return(this->parse_array_(_pValue, _nDepth)); }
			if (ch == '{') { return(this->parse_object_(_pValue, _nDepth)); }
			if (this->match_literal_("null"))  { _pValue->eKind = E_JSON_KIND::Null; return(true); }
			if (this->match_literal_("true"))  { _pValue->eKind = E_JSON_KIND::Bool; _pValue->bValue = true; return(true); }
			if (this->match_literal_("false")) { _pValue->eKind = E_JSON_KIND::Bool; _pValue->bValue = false; return(true); }

			// 원본 json 은 기본 설정에서 NaN/Infinity/-Infinity 를 받는다.
			for (const char* pszConstant : { "NaN", "Infinity", "-Infinity" })
			{
				if (this->match_literal_(pszConstant))
				{
					_pValue->eKind = E_JSON_KIND::Float;
					_pValue->sText = pszConstant;
					return(true);
				}
			}
			return(this->parse_number_(_pValue));
		}

		bool parse_array_(S_JSON_VALUE* _pValue, int _nDepth)
		{
			_pValue->eKind = E_JSON_KIND::Array;
			++m_nPos;
			this->skip_whitespace_();
			if (m_nPos < m_sText.size() && m_sText[m_nPos] == ']') { ++m_nPos; return(true); }

			for (;;)
			{
				this->skip_whitespace_();
				S_JSON_VALUE Item;
				if (!this->parse_value_(&Item, _nDepth + 1)) { return(false); }
				_pValue->Items.push_back(std::move(Item));

				this->skip_whitespace_();
				if (m_nPos >= m_sText.size()) { return(false); }
				if (m_sText[m_nPos] == ',') { ++m_nPos; continue; }
				if (m_sText[m_nPos] == ']') { ++m_nPos; return(true); }
				return(false);
			}
		}

		bool parse_object_(S_JSON_VALUE* _pValue, int _nDepth)
		{
			_pValue->eKind = E_JSON_KIND::Object;
			++m_nPos;
			this->skip_whitespace_();
			if (m_nPos < m_sText.size() && m_sText[m_nPos] == '}') { ++m_nPos; return(true); }

			for (;;)
			{
				this->skip_whitespace_();
				if (m_nPos >= m_sText.size() || m_sText[m_nPos] != '"') { return(false); }
				std::string sKey;
				if (!this->parse_string_(&sKey)) { return(false); }

				this->skip_whitespace_();
				if (m_nPos >= m_sText.size() || m_sText[m_nPos] != ':') { return(false); }
				++m_nPos;

				this->skip_whitespace_();
				S_JSON_VALUE Member;
				if (!this->parse_value_(&Member, _nDepth + 1)) { return(false); }
				_pValue->Set(std::move(sKey), std::move(Member));

				this->skip_whitespace_();
				if (m_nPos >= m_sText.size()) { return(false); }
				if (m_sText[m_nPos] == ',') { ++m_nPos; continue; }
				if (m_sText[m_nPos] == '}') { ++m_nPos; return(true); }
				return(false);
			}
		}

		std::size_t skip_digits_(std::size_t _nPos) const
		{
			while (_nPos < m_sText.size() && is_digit(m_sText[_nPos])) { ++_nPos; }
			return(_nPos);
		}

		// 원본 정규식 -?(0|[1-9]\d*)(\.\d+)?([eE][+-]?\d+)? 과 같은 만큼만 소비한다. 남은 글자는
		// 바깥 문법이 거절한다.
		bool parse_number_(S_JSON_VALUE* _pValue)
		{
			const std::size_t nStart = m_nPos;
			const std::size_t nSize  = m_sText.size();
			std::size_t nPos = nStart;
			if (nPos < nSize && m_sText[nPos] == '-') { ++nPos; }
			if (nPos >= nSize || !is_digit(m_sText[nPos])) { return(false); }
			const std::size_t nDigitStart = nPos;
			nPos = (m_sText[nPos] == '0') ? nPos + 1 : this->skip_digits_(nPos);
			const std::size_t nDigits = nPos - nDigitStart;

			bool bFloat = false;
			if (nPos + 1 < nSize && m_sText[nPos] == '.' && is_digit(m_sText[nPos + 1]))
			{
				nPos = this->skip_digits_(nPos + 1);
				bFloat = true;
			}
			if (nPos < nSize && (m_sText[nPos] == 'e' || m_sText[nPos] == 'E'))
			{
				std::size_t nExponent = nPos + 1;
				if (nExponent < nSize && (m_sText[nExponent] == '+' || m_sText[nExponent] == '-')) { ++nExponent; }
				if (nExponent < nSize && is_digit(m_sText[nExponent]))
				{
					nPos = this->skip_digits_(nExponent);
					bFloat = true;
				}
			}
			m_nPos = nPos;

			const std::string_view sNumber(m_sText.data() + nStart, nPos - nStart);
			if (!bFloat)
			{
				if (nDigits > MAX_INTEGER_DIGITS) { return(false); }
				_pValue->eKind = E_JSON_KIND::Integer;
				_pValue->sText = (sNumber == "-0") ? std::string("0") : std::string(sNumber);
				return(true);
			}

			double dValue = 0.0;
			const auto Parsed = std::from_chars(sNumber.data(), sNumber.data() + sNumber.size(), dValue);
			if (Parsed.ec == std::errc::result_out_of_range)
			{
				dValue = overflows(sNumber) ? std::numeric_limits<double>::infinity() : 0.0;
				if (sNumber[0] == '-') { dValue = -dValue; }
			}
			else if (Parsed.ec != std::errc{}) { return(false); }
			_pValue->eKind = E_JSON_KIND::Float;
			_pValue->sText = float_repr(dValue);
			return(true);
		}

		void append_code_point_(std::string* _pOut, std::uint32_t _nCodePoint)
		{
			if (_nCodePoint < 0x80u)
			{
				_pOut->push_back(static_cast<char>(_nCodePoint));
			}
			else if (_nCodePoint < 0x800u)
			{
				_pOut->push_back(static_cast<char>(0xc0u | (_nCodePoint >> 6)));
				_pOut->push_back(static_cast<char>(0x80u | (_nCodePoint & 0x3fu)));
			}
			else if (_nCodePoint < 0x10000u)
			{
				_pOut->push_back(static_cast<char>(0xe0u | (_nCodePoint >> 12)));
				_pOut->push_back(static_cast<char>(0x80u | ((_nCodePoint >> 6) & 0x3fu)));
				_pOut->push_back(static_cast<char>(0x80u | (_nCodePoint & 0x3fu)));
			}
			else
			{
				_pOut->push_back(static_cast<char>(0xf0u | (_nCodePoint >> 18)));
				_pOut->push_back(static_cast<char>(0x80u | ((_nCodePoint >> 12) & 0x3fu)));
				_pOut->push_back(static_cast<char>(0x80u | ((_nCodePoint >> 6) & 0x3fu)));
				_pOut->push_back(static_cast<char>(0x80u | (_nCodePoint & 0x3fu)));
			}
		}

		bool parse_hex4_(std::uint32_t* _pValue)
		{
			if (m_nPos + 4 > m_sText.size()) { return(false); }
			std::uint32_t nValue = 0;
			for (int i = 0; i < 4; ++i)
			{
				const char ch = m_sText[m_nPos + i];
				std::uint32_t nDigit = 0;
				if (ch >= '0' && ch <= '9')      { nDigit = static_cast<std::uint32_t>(ch - '0'); }
				else if (ch >= 'a' && ch <= 'f') { nDigit = static_cast<std::uint32_t>(ch - 'a' + 10); }
				else if (ch >= 'A' && ch <= 'F') { nDigit = static_cast<std::uint32_t>(ch - 'A' + 10); }
				else { return(false); }
				nValue = (nValue << 4) | nDigit;
			}
			m_nPos += 4;
			*_pValue = nValue;
			return(true);
		}

		bool parse_string_(std::string* _pOut)
		{
			++m_nPos;
			for (;;)
			{
				if (m_nPos >= m_sText.size()) { return(false); }
				const unsigned char ch = static_cast<unsigned char>(m_sText[m_nPos]);
				if (ch == '"') { ++m_nPos; return(true); }

				// 원본 디코더는 strict 기본값이라 제어문자를 그대로 담은 문자열을 거부한다.
				if (ch < 0x20) { return(false); }

				if (ch != '\\') { _pOut->push_back(m_sText[m_nPos]); ++m_nPos; continue; }

				++m_nPos;
				if (m_nPos >= m_sText.size()) { return(false); }
				const char chEscape = m_sText[m_nPos];
				++m_nPos;
				switch (chEscape)
				{
				case '"':  _pOut->push_back('"');  break;
				case '\\': _pOut->push_back('\\'); break;
				case '/':  _pOut->push_back('/');  break;
				case 'b':  _pOut->push_back('\b'); break;
				case 'f':  _pOut->push_back('\f'); break;
				case 'n':  _pOut->push_back('\n'); break;
				case 'r':  _pOut->push_back('\r'); break;
				case 't':  _pOut->push_back('\t'); break;
				case 'u':
				{
					std::uint32_t nFirst = 0;
					if (!this->parse_hex4_(&nFirst)) { return(false); }
					if (nFirst >= 0xd800u && nFirst <= 0xdbffu)
					{
						if (m_nPos + 6 > m_sText.size()) { return(false); }
						if (m_sText[m_nPos] != '\\' || m_sText[m_nPos + 1] != 'u') { return(false); }
						m_nPos += 2;
						std::uint32_t nSecond = 0;
						if (!this->parse_hex4_(&nSecond)) { return(false); }
						if (nSecond < 0xdc00u || nSecond > 0xdfffu) { return(false); }
						const std::uint32_t nCodePoint =
							0x10000u + ((nFirst - 0xd800u) << 10) + (nSecond - 0xdc00u);
						this->append_code_point_(_pOut, nCodePoint);
					}
					else if (nFirst >= 0xdc00u && nFirst <= 0xdfffu)
					{
						return(false);
					}
					else
					{
						this->append_code_point_(_pOut, nFirst);
					}
					break;
				}
				default:
					return(false);
				}
			}
		}

		const std::string& m_sText;
		std::size_t        m_nPos{ 0 };
	};

	void append_string(std::string* _pOut, const std::string& _sValue)
	{
		_pOut->push_back('"');
		for (char chRaw : _sValue)
		{
			const unsigned char ch = static_cast<unsigned char>(chRaw);
			switch (ch)
			{
			case '"':  _pOut->append("\\\""); break;
			case '\\': _pOut->append("\\\\"); break;
			case '\b': _pOut->append("\\b");  break;
			case '\f': _pOut->append("\\f");  break;
			case '\n': _pOut->append("\\n");  break;
			case '\r': _pOut->append("\\r");  break;
			case '\t': _pOut->append("\\t");  break;
			default:
				if (ch < 0x20)
				{
					static const char HEX[] = "0123456789abcdef";
					_pOut->append("\\u00");
					_pOut->push_back(HEX[ch >> 4]);
					_pOut->push_back(HEX[ch & 0x0fu]);
				}
				else
				{
					// ensure_ascii=False 라 UTF-8 바이트는 그대로 나간다.
					_pOut->push_back(chRaw);
				}
				break;
			}
		}
		_pOut->push_back('"');
	}

	void append_value(std::string* _pOut, const S_JSON_VALUE& _Value, E_JSON_STYLE _eStyle)
	{
		const char* pszItem = (_eStyle == E_JSON_STYLE::Compact) ? "," : ", ";
		const char* pszKey  = (_eStyle == E_JSON_STYLE::Compact) ? ":" : ": ";
		switch (_Value.eKind)
		{
		case E_JSON_KIND::Null:    _pOut->append("null"); break;
		case E_JSON_KIND::Bool:    _pOut->append(_Value.bValue ? "true" : "false"); break;
		case E_JSON_KIND::Integer:
		case E_JSON_KIND::Float:   _pOut->append(_Value.sText); break;
		case E_JSON_KIND::String:  append_string(_pOut, _Value.sText); break;
		case E_JSON_KIND::Array:
			_pOut->push_back('[');
			for (std::size_t i = 0; i < _Value.Items.size(); ++i)
			{
				if (i != 0) { _pOut->append(pszItem); }
				append_value(_pOut, _Value.Items[i], _eStyle);
			}
			_pOut->push_back(']');
			break;
		case E_JSON_KIND::Object:
			_pOut->push_back('{');
			for (std::size_t i = 0; i < _Value.Members.size(); ++i)
			{
				if (i != 0) { _pOut->append(pszItem); }
				append_string(_pOut, _Value.Members[i].first);
				_pOut->append(pszKey);
				append_value(_pOut, _Value.Members[i].second, _eStyle);
			}
			_pOut->push_back('}');
			break;
		}
	}
}

namespace pynote::core::text
{
	// CEILING: 키 탐색이 선형이라 키가 아주 많은 객체의 해석은 O(n^2) 다. 필요해지면 해시 색인을 둔다.
	const S_JSON_VALUE* S_JSON_VALUE::Find(std::string_view _sKey) const noexcept
	{
		for (const auto& Member : Members)
		{
			if (Member.first == _sKey) { return(&Member.second); }
		}
		return(nullptr);
	}

	void S_JSON_VALUE::Set(std::string _sKey, S_JSON_VALUE _Value)
	{
		for (auto& Member : Members)
		{
			if (Member.first == _sKey)
			{
				Member.second = std::move(_Value);
				return;
			}
		}
		Members.emplace_back(std::move(_sKey), std::move(_Value));
	}

	bool JsonParse(const std::string& _sText, S_JSON_VALUE* _pOut)
	{
		C_JSON_PARSER Parser(_sText);
		S_JSON_VALUE  Parsed;
		if (!Parser.ParseDocument(&Parsed)) { return(false); }
		*_pOut = std::move(Parsed);
		return(true);
	}

	std::string JsonDump(const S_JSON_VALUE& _Value, E_JSON_STYLE _eStyle)
	{
		std::string sResult;
		append_value(&sResult, _Value, _eStyle);
		return(sResult);
	}

	S_JSON_VALUE JsonString(std::string _sValue)
	{
		S_JSON_VALUE Value;
		Value.eKind = E_JSON_KIND::String;
		Value.sText = std::move(_sValue);
		return(Value);
	}

	S_JSON_VALUE JsonInteger(std::int64_t _nValue)
	{
		S_JSON_VALUE Value;
		Value.eKind = E_JSON_KIND::Integer;
		Value.sText = std::to_string(_nValue);
		return(Value);
	}

	S_JSON_VALUE JsonBool(bool _bValue)
	{
		S_JSON_VALUE Value;
		Value.eKind  = E_JSON_KIND::Bool;
		Value.bValue = _bValue;
		return(Value);
	}
}
