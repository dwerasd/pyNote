#pragma once

// 편집 컨트롤의 끌어 놓기(W5 S5 [W5-drop]). 원본 대조 정본은 editor/card_editor.py 의
// dragEnterEvent·dragMoveEvent·dropEvent·_file_paths_from_mime 와 Qt 평문 편집기의 내부 끌기다.
// 이 파일은 데이터 판정·효과 결정·OLE 개체를 맡는다. 본문을 바꾸는 C_TEXT_EDITOR 의
// 끌어 놓기 멤버도 같은 cpp 에 정의한다.

#include <windows.h>
#include <ole2.h>

#include <functional>
#include <string>
#include <vector>

// 이 프로세스의 편집기에서 시작한 끌기를 알아보는 전용 인터페이스(원본 event.source() 자리).
struct __declspec(uuid("5B1A6C2E-7F0D-4D0B-9C0E-2F4C8A1D6B93")) I_EDITOR_DRAG_SOURCE : public IUnknown
{
	virtual const void* STDMETHODCALLTYPE SourceEditor() = 0;
};

enum class E_EDITOR_DROP_KIND { Refused, Files, Text };

struct S_EDITOR_DROP_DATA
{
	E_EDITOR_DROP_KIND eKind{ E_EDITOR_DROP_KIND::Refused };
	std::vector<std::wstring> Paths;
	std::wstring sText;
	// 편집기에서 시작한 끌기면 그 편집기다.
	const void* pSource{ nullptr };
};

// 카드 MIME 은 거절, URL 은 전부 로컬 파일일 때만 파일, 그 밖에는 빈 글이 아닌 글만 받는다.
S_EDITOR_DROP_DATA ReadEditorDropData(IDataObject* _pData);
// 돌려줄 DROPEFFECT 하나다. 받지 않으면 DROPEFFECT_NONE.
DWORD EditorDropEffect(const S_EDITOR_DROP_DATA& _Data, DWORD _nKeyState, DWORD _nAllowed) noexcept;

struct IDropTargetHelper;

struct S_EDITOR_DROP_HOST
{
	// (데이터, 키 상태, 화면 좌표, 허용 효과) -> 효과
	std::function<DWORD(const S_EDITOR_DROP_DATA&, DWORD, POINTL, DWORD)> Over;
	std::function<void()> Leave;
	std::function<DWORD(const S_EDITOR_DROP_DATA&, DWORD, POINTL, DWORD)> Drop;
	// 셸의 끌기 그림 도우미(없으면 그림 없이 동작한다). 대상이 참조를 하나 더 잡는다.
	IDropTargetHelper* pHelper{ nullptr };
	HWND hWindow{ nullptr };
};

// 아래 셋은 참조 수 1 로 만든다.
IDropTarget* CreateEditorDropTarget(S_EDITOR_DROP_HOST _Host);
IDataObject* CreateEditorDragData(const void* _pSource, const std::wstring& _sText);
IDropSource* CreateEditorDropSource();
// 컨트롤이 사라진 뒤 OLE 가 참조를 들고 있어도 호출이 닿지 않게 한다.
void DetachEditorDropTarget(IDropTarget* _pTarget) noexcept;
bool IsEditorDropTargetAttached(IDropTarget* _pTarget) noexcept;
bool EditorDropTargetHasHelper(IDropTarget* _pTarget) noexcept;

inline constexpr UINT_PTR EDITOR_DROP_TIMER_ID = 3;
// Qt 평문 편집기의 끌기 중 자동 스크롤 주기와 가장자리 폭(DIP)이다.
inline constexpr UINT EDITOR_DROP_SCROLL_MS = 100;
inline constexpr float EDITOR_DROP_SCROLL_BAND_DIP = 20.0f;
// Qt startDragDistance - 선택 안에서 누른 뒤 이만큼 넘게 움직이면 끌기다.
inline constexpr float EDITOR_DRAG_START_DIP = 10.0f;
