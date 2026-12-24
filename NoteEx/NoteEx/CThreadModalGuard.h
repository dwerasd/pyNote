#pragma once

// 모달 상자를 여는 동안 이 스레드의 다른 최상위 창을 막는다(원본 QMessageBox 의 ApplicationModal
// 대응). MessageBoxW 는 소유 창 하나만 막는데 앱의 창은 모두 한 스레드를 쓴다.

#include <windows.h>

#include <vector>

// CEILING: 가드가 선 뒤에 생긴 창은 막지 않는다. 상자가 열린 채 새 창을 띄우는 경로가 생기면
// WH_CBT 훅으로 생성을 가로채거나 앱이 그 요청을 상자 뒤로 미룬다.
class C_THREAD_MODAL_GUARD final
{
public:
	// _hOwner 의 최상위 창은 건드리지 않는다 - 상자가 스스로 막고 푼다.
	explicit C_THREAD_MODAL_GUARD(HWND _hOwner)
		: m_hOwner(_hOwner ? ::GetAncestor(_hOwner, GA_ROOT) : nullptr)
	{
		::EnumThreadWindows(::GetCurrentThreadId(), &C_THREAD_MODAL_GUARD::disable_,
			reinterpret_cast<LPARAM>(this));
	}

	// 우리가 막은 창 가운데 남아 있는 것만 되살린다.
	~C_THREAD_MODAL_GUARD()
	{
		for (const HWND hWnd : m_Disabled)
		{
			if (::IsWindow(hWnd)) { ::EnableWindow(hWnd, TRUE); }
		}
	}

	C_THREAD_MODAL_GUARD(const C_THREAD_MODAL_GUARD&) = delete;
	C_THREAD_MODAL_GUARD& operator=(const C_THREAD_MODAL_GUARD&) = delete;

private:
	static BOOL CALLBACK disable_(HWND _hWnd, LPARAM _lParam)
	{
		auto* pGuard = reinterpret_cast<C_THREAD_MODAL_GUARD*>(_lParam);
		if (_hWnd != pGuard->m_hOwner && ::IsWindowVisible(_hWnd) && ::IsWindowEnabled(_hWnd))
		{
			pGuard->m_Disabled.push_back(_hWnd);
			::EnableWindow(_hWnd, FALSE);
		}
		return(TRUE);
	}

	HWND m_hOwner{ nullptr };
	std::vector<HWND> m_Disabled;
};
