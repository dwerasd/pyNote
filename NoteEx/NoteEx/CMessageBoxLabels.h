#pragma once

// MessageBox 의 예·아니요·취소 단추 글자를 원본 상자의 라벨로 바꾼다. comctl32 v6 TaskDialog 를 쓸 수
// 없어 상자가 활성화될 때 CBT 훅으로 글자만 바꾼다. 객체가 사는 동안 이 스레드의 상자에만 걸린다.

#include <windows.h>

class C_MESSAGE_BOX_LABELS final
{
public:
	C_MESSAGE_BOX_LABELS(const wchar_t* _pYes, const wchar_t* _pNo, const wchar_t* _pCancel) noexcept
		: m_pYes(_pYes), m_pNo(_pNo), m_pCancel(_pCancel), m_pPrevious(current_())
	{
		current_() = this;
		m_hHook = ::SetWindowsHookExW(WH_CBT, &C_MESSAGE_BOX_LABELS::Proc, nullptr, ::GetCurrentThreadId());
	}
	~C_MESSAGE_BOX_LABELS()
	{
		if (m_hHook) { ::UnhookWindowsHookEx(m_hHook); }
		current_() = m_pPrevious;
	}
	C_MESSAGE_BOX_LABELS(const C_MESSAGE_BOX_LABELS&) = delete;
	C_MESSAGE_BOX_LABELS& operator=(const C_MESSAGE_BOX_LABELS&) = delete;

private:
	static const C_MESSAGE_BOX_LABELS*& current_() noexcept
	{
		static thread_local const C_MESSAGE_BOX_LABELS* pCurrent = nullptr;
		return(pCurrent);
	}

	static LRESULT CALLBACK Proc(int _nCode, WPARAM _wParam, LPARAM _lParam)
	{
		const HWND hBox = reinterpret_cast<HWND>(_wParam);
		const C_MESSAGE_BOX_LABELS* pLabels = current_();
		if (_nCode == HCBT_ACTIVATE && pLabels && ::GetDlgItem(hBox, IDYES))
		{
			::SetDlgItemTextW(hBox, IDYES, pLabels->m_pYes);
			::SetDlgItemTextW(hBox, IDNO, pLabels->m_pNo);
			::SetDlgItemTextW(hBox, IDCANCEL, pLabels->m_pCancel);
		}
		return(::CallNextHookEx(nullptr, _nCode, _wParam, _lParam));
	}

	const wchar_t* m_pYes;
	const wchar_t* m_pNo;
	const wchar_t* m_pCancel;
	const C_MESSAGE_BOX_LABELS* m_pPrevious;
	HHOOK m_hHook{};
};
