#pragma once

#include "pynote/core/application/import_controller.h"

#include <windows.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// 파이썬 원본 ui/import_dialog.py 의 ImportDialog 와, 그 컨트롤러를 UI 스레드에 잇는
// 작업 스레드 호스트다. 모달 API(파일 선택·경고 상자)는 주입한다 - 시험에서 실제 대화
// 상자를 여는 기본값이 없다.

struct S_IMPORT_DIALOG_PORTS
{
	// 원본 QFileDialog.getOpenFileName(self, "파일 가져오기", "", "모든 파일 (*)").
	// 값이 없거나 빈 문자열이면 취소다 - 기존 경로를 그대로 둔다.
	std::function<std::optional<std::wstring>(HWND _hOwner)> PickFile;
	// 원본 QMessageBox.warning(self, title, message).
	std::function<void(HWND _hOwner, const std::wstring& _sTitle, const std::wstring& _sMessage)> ReportWarning;
};

namespace pynote::shell
{
	// 결선부가 포트에 꽂는 실제 구현이다. 선택 상자는 원본 Qt 처럼 '/' 구분 경로를 돌려준다.
	std::optional<std::wstring> PickImportFileWithSystemDialog(HWND _hOwner);
	void ShowImportWarningBox(HWND _hOwner, const std::wstring& _sTitle, const std::wstring& _sMessage);
}

class C_IMPORT_DIALOG final
{
public:
	explicit C_IMPORT_DIALOG(S_IMPORT_DIALOG_PORTS _Ports) : m_Ports(std::move(_Ports)) {}
	~C_IMPORT_DIALOG();
	C_IMPORT_DIALOG(const C_IMPORT_DIALOG&) = delete;
	C_IMPORT_DIALOG& operator=(const C_IMPORT_DIALOG&) = delete;

	// 열면서 이 스레드의 보이는 다른 최상위 창을 막는다(원본 exec 의 ApplicationModal).
	bool Open(HINSTANCE _hInstance, HWND _hOwner);
	// 열고 닫힐 때까지 메시지를 돌린다. 확정하면 true. WM_QUIT 는 다시 게시한다.
	bool RunModal(HINSTANCE _hInstance, HWND _hOwner);
	void Cancel() noexcept;
	// 대화 상자가 열린 뒤에 생긴 창을 막는다. 원본 exec 은 ApplicationModal 이라 뒤에 생긴 창도
	// 입력을 받지 않는다. 닫힐 때 Open 에서 막은 창과 함께 다시 켠다.
	void Block(HWND _hWnd);
	bool IsOpen() const noexcept;
	bool Accepted() const noexcept { return m_bAccepted; }
	// 선택한 경로. 선택한 적이 없으면 값이 없다(원본 selected_path).
	std::optional<std::wstring> SelectedPath() const;
	HWND Hwnd() const noexcept { return m_hWnd; }
	HWND PathHwnd() const noexcept { return m_hPath; }
	HWND BrowseHwnd() const noexcept { return m_hBrowse; }

private:
	static INT_PTR CALLBACK DialogProcedure(HWND, UINT, WPARAM, LPARAM);
	INT_PTR handle_message_(UINT, WPARAM, LPARAM);
	bool create_controls_();
	void choose_file_();
	void accept_if_valid_();
	void close_(bool _bAccepted) noexcept;
	void enable_others_() noexcept;
	std::wstring path_text_() const;

	S_IMPORT_DIALOG_PORTS m_Ports;
	HINSTANCE m_hInstance{ nullptr };
	HWND m_hOwner{ nullptr };
	HWND m_hWnd{ nullptr };
	HWND m_hPath{ nullptr };
	HWND m_hBrowse{ nullptr };
	HWND m_hPreviousFocus{ nullptr };
	std::vector<HWND> m_Disabled;
	std::wstring m_sSelected;
	bool m_bAccepted{ false };
};

// 컨트롤러의 TaskRunner·OwnerPoster 를 std::thread 와 메시지 전용 창으로 구현한다.
// Destroy 는 게시 대기열을 버리고 실행 중인 작업 스레드를 모두 join 한다 - 원본 앱 종료의
// QThreadPool 대기와 같다. 파이프라인·파서보다 먼저 파괴해야 한다. 생성한 스레드에서만 쓴다.
// CEILING: 요청마다 스레드 하나다(원본은 전역 풀이 동시 수를 제한). 대량 요청 경로가 생기면
// 풀로 바꾼다.
class C_IMPORT_WORKER_HOST final
{
public:
	C_IMPORT_WORKER_HOST() = default;
	~C_IMPORT_WORKER_HOST();
	C_IMPORT_WORKER_HOST(const C_IMPORT_WORKER_HOST&) = delete;
	C_IMPORT_WORKER_HOST& operator=(const C_IMPORT_WORKER_HOST&) = delete;

	bool Initialize(HINSTANCE _hInstance);
	void Destroy() noexcept;
	// 아래 두 함수가 돌려준 것은 호스트가 사라진 뒤에 불러도 안전하다(작업을 버린다).
	pynote::core::application::ImportTaskRunner TaskRunner() const;
	pynote::core::application::ImportOwnerPoster OwnerPoster() const;
	HWND Hwnd() const noexcept;

private:
	struct S_SHARED;
	static LRESULT CALLBACK WindowProcedure(HWND, UINT, WPARAM, LPARAM);

	std::shared_ptr<S_SHARED> m_pShared;
};

namespace pynote::shell
{
	// 원본 MainWindow._open_import_dialog. 컨트롤러가 없으면 아무것도 하지 않는다. 활성
	// 문서 ID 는 확정한 뒤에 읽는다. 요청을 시작했으면 true. _Running 은 대화 상자가 도는 동안
	// 그 객체를, 끝나면 nullptr 을 받는다(그 사이 생긴 창을 Block 하는 자리).
	bool RunImportDialog(HINSTANCE _hInstance, HWND _hOwner,
		pynote::core::application::C_IMPORT_CONTROLLER* _pController,
		const std::string& _sRequestWindowId,
		const std::function<std::optional<std::string>()>& _ActiveDocumentId,
		S_IMPORT_DIALOG_PORTS _Ports,
		const std::function<void(C_IMPORT_DIALOG*)>& _Running = {});
}
