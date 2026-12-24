#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// 파이썬 str 동작 이식. core 내부 전용이다.

namespace pynote::core::text::detail
{
	// ---------------------------------------------------------------------------------------
	// 파이썬 str.strip() 이식. 인자 없는 strip 은 ASCII 공백이 아니라 유니코드 공백 전부를
	// 걷어내므로(str.isspace() 기준) 검색어 정규화를 ASCII 로 좁히면 동작이 달라진다.
	// ---------------------------------------------------------------------------------------
	inline bool is_python_space(std::uint32_t _nCodePoint)
	{
		return((_nCodePoint >= 0x0009u && _nCodePoint <= 0x000du)
			|| (_nCodePoint >= 0x001cu && _nCodePoint <= 0x001fu)
			|| _nCodePoint == 0x0020u
			|| _nCodePoint == 0x0085u
			|| _nCodePoint == 0x00a0u
			|| _nCodePoint == 0x1680u
			|| (_nCodePoint >= 0x2000u && _nCodePoint <= 0x200au)
			|| _nCodePoint == 0x2028u
			|| _nCodePoint == 0x2029u
			|| _nCodePoint == 0x202fu
			|| _nCodePoint == 0x205fu
			|| _nCodePoint == 0x3000u);
	}

	// 성공하면 코드포인트와 바이트 길이를 채운다. 잘못된 바이트열이면 실패다.
	inline bool decode_utf8(const std::string& _sText, std::size_t _nPos, std::uint32_t* _pCodePoint, std::size_t* _pLength)
	{
		const std::size_t nSize = _sText.size();
		if (_nPos >= nSize) { return(false); }

		const unsigned char by0 = static_cast<unsigned char>(_sText[_nPos]);
		std::size_t   nLength    = 0;
		std::uint32_t nCodePoint = 0;
		if (by0 < 0x80u)                      { nLength = 1; nCodePoint = by0; }
		else if ((by0 & 0xe0u) == 0xc0u)      { nLength = 2; nCodePoint = by0 & 0x1fu; }
		else if ((by0 & 0xf0u) == 0xe0u)      { nLength = 3; nCodePoint = by0 & 0x0fu; }
		else if ((by0 & 0xf8u) == 0xf0u)      { nLength = 4; nCodePoint = by0 & 0x07u; }
		else                                  { return(false); }

		if (_nPos + nLength > nSize) { return(false); }
		for (std::size_t i = 1; i < nLength; ++i)
		{
			const unsigned char by = static_cast<unsigned char>(_sText[_nPos + i]);
			if ((by & 0xc0u) != 0x80u) { return(false); }
			nCodePoint = (nCodePoint << 6) | (by & 0x3fu);
		}

		*_pCodePoint = nCodePoint;
		*_pLength    = nLength;
		return(true);
	}

	inline std::string python_strip(const std::string& _sText)
	{
		// (바이트 오프셋, 길이, 코드포인트) 를 앞에서부터 모아 두고 양끝을 판정한다.
		std::vector<std::size_t>   Offsets;
		std::vector<std::size_t>   Lengths;
		std::vector<std::uint32_t> CodePoints;

		std::size_t nPos = 0;
		while (nPos < _sText.size())
		{
			std::uint32_t nCodePoint = 0;
			std::size_t   nLength    = 0;
			if (!decode_utf8(_sText, nPos, &nCodePoint, &nLength))
			{
				// 잘못된 바이트는 공백이 아닌 것으로 본다.
				nCodePoint = 0xfffdu;
				nLength    = 1;
			}
			Offsets.push_back(nPos);
			Lengths.push_back(nLength);
			CodePoints.push_back(nCodePoint);
			nPos += nLength;
		}

		std::size_t nFirst = 0;
		while (nFirst < CodePoints.size() && is_python_space(CodePoints[nFirst])) { ++nFirst; }
		if (nFirst == CodePoints.size()) { return(std::string{}); }

		std::size_t nLast = CodePoints.size() - 1;
		while (nLast > nFirst && is_python_space(CodePoints[nLast])) { --nLast; }

		const std::size_t nStart = Offsets[nFirst];
		const std::size_t nEnd   = Offsets[nLast] + Lengths[nLast];
		return(_sText.substr(nStart, nEnd - nStart));
	}
}
