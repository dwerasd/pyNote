#pragma once

// 편집 컨트롤(C_TEXT_EDITOR)의 UIA 공급자 - 값·텍스트 패턴과 알림(W5 S6).
// 원본 대조 정본은 원본이 쓰는 Qt 6.9.1 의 Windows UIA 제공자다.

#include <windows.h>

#include <atomic>
#include <memory>

class C_TEXT_EDITOR;

// 창이 죽으면 nullptr 이 되는 수명 플래그. 클라이언트가 들고 있는 공급자·범위가 함께 본다.
using TextEditorLiveness = std::shared_ptr<std::atomic<C_TEXT_EDITOR*>>;

// WM_GETOBJECT(UiaRootObjectId) 의 응답이다.
LRESULT ReturnTextEditorProvider(HWND _hWnd, WPARAM _wParam, LPARAM _lParam, const TextEditorLiveness& _pLiveness);
void RaiseTextEditorEvent(const TextEditorLiveness& _pLiveness, int _nEventId);
