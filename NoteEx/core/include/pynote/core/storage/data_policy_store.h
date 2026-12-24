#pragma once

#include <cstdint>
#include <string>

// core 계층. Win32/WTL/DirectWrite 헤더를 포함하지 않는다.

namespace pynote::core::storage
{
	class C_DATABASE;

	// data_policy_settings 단일 행(v0002)에 쓰는 값. 파이썬 원본
	// infrastructure/settings.py 의 DataPolicySettingsStore.save 인자와 1:1 이다.
	struct S_DATA_POLICY_UPDATE
	{
		std::int64_t nDraftIdleMs{ 0 };
		std::string  sSplitPolicy;
		std::int64_t nPreviewLines{ 0 };
		double       dBackupIntervalHours{ 0.0 };
		std::int64_t nTrashRetentionDays{ 0 };
	};

	// 값 검증 실패는 원본의 ValueError 순서·문안 그대로이고 DB 를 건드리지 않는다.
	// 실패 사유는 _Database.LastError() 에 남는다.
	bool SaveDataPolicy(
		C_DATABASE& _Database, const S_DATA_POLICY_UPDATE& _Update, std::int64_t _nUpdatedAtUs);
}
