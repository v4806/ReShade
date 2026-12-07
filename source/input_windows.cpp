/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "input.hpp"
#include "dll_log.hpp"
#include "hook_manager.hpp"
#include <atomic>
#include <shared_mutex>
#include <unordered_map>
#include <cstring> // std::memset
#include <algorithm> // std::any_of, std::copy_n, std::max_element
#include <functional>
#include <utility>
#include <vector>
#include <cwchar>
#include <Windows.h>
#include <imm.h>
#include <msctf.h>
#include <olectl.h>
#pragma comment(lib, "imm32.lib")
#pragma comment(lib, "uuid.lib")

extern bool is_uwp_app();

extern HANDLE g_exit_event;
static std::shared_mutex s_windows_mutex;
static std::unordered_map<HWND, unsigned int> s_raw_input_windows;
static std::unordered_map<HWND, std::weak_ptr<reshade::input>> s_windows;
static RECT  s_last_clip_cursor = {};
static bool  s_has_clip_cursor = false;
static bool  s_was_foreground = false;
static POINT s_last_cursor_position = {};
static std::atomic<bool> s_block_mouse = false;
static std::atomic<bool> s_block_keyboard = false;
static std::atomic<bool> s_block_cursor_warping = false;
static std::atomic<bool> s_clip_cursor_override = false;
static std::atomic<bool> s_overlay_cursor_override = false;
static std::atomic<int> s_overlay_cursor_shape = 0;
static std::atomic<HWND> s_active_ime_edit_window = nullptr;

static UINT get_ime_input_message()
{
	static const UINT message = RegisterWindowMessageW(L"ReShade.Input.SetTextInputActive");
	return message;
}

static UINT get_ime_position_message()
{
	static const UINT message = RegisterWindowMessageW(L"ReShade.Input.SetTextInputPosition");
	return message;
}

static UINT get_overlay_cursor_message()
{
	static const UINT message = RegisterWindowMessageW(L"ReShade.Input.SetOverlayCursorHidden");
	return message;
}

static bool is_overlay_ime_input_focused()
{
	const HWND edit_window = s_active_ime_edit_window.load();
	return edit_window != nullptr && GetFocus() == edit_window;
}
namespace
{
	constexpr TsViewCookie text_store_view = 0;

	class overlay_text_store final : public ITextStoreACP, public ITfContextOwnerCompositionSink
	{
	public:
		using text_callback = std::function<void(const std::wstring &)>;

		overlay_text_store(HWND edit_window, text_callback on_commit, text_callback on_composition) :
			_edit_window(edit_window), _on_commit(std::move(on_commit)), _on_composition(std::move(on_composition))
		{
		}
		~overlay_text_store()
		{
			if (_sink != nullptr)
				_sink->Release();
			if (_sink_owner != nullptr)
				_sink_owner->Release();
		}

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv_object) override
		{
			if (ppv_object == nullptr)
				return E_POINTER;
			*ppv_object = nullptr;
			if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(ITextStoreACP)))
				*ppv_object = static_cast<ITextStoreACP *>(this);
			else if (IsEqualIID(riid, __uuidof(ITfContextOwnerCompositionSink)))
				*ppv_object = static_cast<ITfContextOwnerCompositionSink *>(this);
			else
				return E_NOINTERFACE;
			AddRef();
			return S_OK;
		}
		ULONG STDMETHODCALLTYPE AddRef() override
		{
			return static_cast<ULONG>(InterlockedIncrement(&_ref_count));
		}
		ULONG STDMETHODCALLTYPE Release() override
		{
			const LONG ref_count = InterlockedDecrement(&_ref_count);
			if (ref_count == 0)
			{
				delete this;
				return 0;
			}
			return static_cast<ULONG>(ref_count);
		}

		HRESULT STDMETHODCALLTYPE AdviseSink(REFIID riid, IUnknown *unknown, DWORD mask) override
		{
			if (unknown == nullptr || !IsEqualIID(riid, __uuidof(ITextStoreACPSink)))
				return E_INVALIDARG;
			if (_sink != nullptr)
			{
				if (_sink_owner != unknown)
					return CONNECT_E_ADVISELIMIT;
				_mask = mask;
				return S_OK;
			}
			if (FAILED(unknown->QueryInterface(__uuidof(ITextStoreACPSink), reinterpret_cast<void **>(&_sink))))
				return E_NOINTERFACE;
			unknown->QueryInterface(IID_IUnknown, reinterpret_cast<void **>(&_sink_owner));
			_mask = mask;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE UnadviseSink(IUnknown *unknown) override
		{
			if (unknown == nullptr || _sink_owner != unknown)
				return CONNECT_E_NOCONNECTION;
			_sink->Release();
			_sink = nullptr;
			_sink_owner->Release();
			_sink_owner = nullptr;
			_mask = 0;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE RequestLock(DWORD lock_flags, HRESULT *session_result) override
		{
			if (_sink == nullptr)
				return E_UNEXPECTED;
			if (session_result == nullptr)
				return E_INVALIDARG;
			*session_result = E_FAIL;
			if (_locked)
			{
				if ((lock_flags & TS_LF_SYNC) != 0)
					*session_result = TS_E_SYNCHRONOUS;
				return S_OK;
			}
			_locked = true;
			_lock_type = lock_flags;
			*session_result = _sink->OnLockGranted(lock_flags);
			_locked = false;
			_lock_type = 0;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetStatus(TS_STATUS *status) override
		{
			if (status == nullptr)
				return E_INVALIDARG;
			status->dwDynamicFlags = 0;
			status->dwStaticFlags = TS_SS_TRANSITORY;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE QueryInsert(LONG start, LONG end, ULONG cch, LONG *result_start, LONG *result_end) override
		{
			if (result_start == nullptr || result_end == nullptr)
				return E_INVALIDARG;
			const LONG length = static_cast<LONG>(get_edit_text().size());
			if (start > end || end > length)
				return E_INVALIDARG;
			*result_start = start;
			*result_end = start + static_cast<LONG>(cch);
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetSelection(ULONG index, ULONG count, TS_SELECTION_ACP *selection, ULONG *fetched) override
		{
			if (selection == nullptr || fetched == nullptr)
				return E_INVALIDARG;
			*fetched = 0;
			if (!is_locked(TS_LF_READ))
				return TS_E_NOLOCK;
			if (index == TF_DEFAULT_SELECTION)
				index = 0;
			if (index != 0 || count == 0)
				return E_INVALIDARG;
			DWORD start = 0, end = 0;
			SendMessageW(_edit_window, EM_GETSEL, reinterpret_cast<WPARAM>(&start), reinterpret_cast<LPARAM>(&end));
			selection[0].acpStart = static_cast<LONG>(start);
			selection[0].acpEnd = static_cast<LONG>(end);
			selection[0].style.ase = TS_AE_END;
			selection[0].style.fInterimChar = FALSE;
			*fetched = 1;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE SetSelection(ULONG count, const TS_SELECTION_ACP *selection) override
		{
			if (selection == nullptr || count == 0)
				return E_INVALIDARG;
			if (count > 1)
				return E_INVALIDARG;
			if (!is_locked(TS_LF_READWRITE))
				return TS_E_NOLOCK;
			SendMessageW(_edit_window, EM_SETSEL, selection[0].acpStart, selection[0].acpEnd);
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetText(LONG start, LONG end, WCHAR *plain, ULONG plain_capacity, ULONG *plain_length, TS_RUNINFO *run_info, ULONG run_info_capacity, ULONG *run_info_length, LONG *next_acp) override
		{
			if (!is_locked(TS_LF_READ))
				return TS_E_NOLOCK;
			const std::wstring text = get_edit_text();
			const LONG length = static_cast<LONG>(text.size());
			if (plain_length != nullptr) *plain_length = 0;
			if (run_info_length != nullptr) *run_info_length = 0;
			if (next_acp != nullptr) *next_acp = start;
			if (start < 0 || start > length)
				return TS_E_INVALIDPOS;
			if (start == length)
				return S_OK;
			if (end < start)
				end = length;
			ULONG count = static_cast<ULONG>(std::min<LONG>(end - start, plain_capacity));
			if (plain != nullptr && count != 0)
				std::wmemcpy(plain, text.data() + start, count);
			if (plain_length != nullptr)
				*plain_length = count;
			if (run_info != nullptr && run_info_capacity != 0)
			{
				run_info[0].type = TS_RT_PLAIN;
				run_info[0].uCount = count;
				if (run_info_length != nullptr) *run_info_length = 1;
			}
			if (next_acp != nullptr) *next_acp = start + static_cast<LONG>(count);
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE SetText(DWORD flags, LONG start, LONG end, const WCHAR *text, ULONG cch, TS_TEXTCHANGE *change) override
		{
			if (!is_locked(TS_LF_READWRITE))
				return TS_E_NOLOCK;
			if (text == nullptr && cch != 0)
				return E_INVALIDARG;
			std::wstring current = get_edit_text();
			const LONG length = static_cast<LONG>(current.size());
			if (start < 0 || start > length || end < start || end > length)
				return TS_E_INVALIDPOS;
			const std::wstring replacement(text != nullptr ? text : L"", cch);
			current.replace(static_cast<size_t>(start), static_cast<size_t>(end - start), replacement);
			apply_edit_text(current, start + static_cast<LONG>(cch));
			if (change != nullptr)
			{
				change->acpStart = start;
				change->acpOldEnd = end;
				change->acpNewEnd = start + static_cast<LONG>(cch);
			}
			notify_text_change(start, end, start + static_cast<LONG>(cch));
			update_composition_text();
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetFormattedText(LONG, LONG, IDataObject **data_object) override
		{
			if (data_object != nullptr) *data_object = nullptr;
			return E_NOTIMPL;
		}
		HRESULT STDMETHODCALLTYPE GetEmbedded(LONG, REFGUID, REFIID, IUnknown **unknown) override
		{
			if (unknown != nullptr) *unknown = nullptr;
			return E_NOTIMPL;
		}
		HRESULT STDMETHODCALLTYPE QueryInsertEmbedded(const GUID *, const FORMATETC *, BOOL *insertable) override
		{
			if (insertable != nullptr) *insertable = FALSE;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE InsertEmbedded(DWORD, LONG, LONG, IDataObject *, TS_TEXTCHANGE *) override
		{
			return E_NOTIMPL;
		}
		HRESULT STDMETHODCALLTYPE RequestSupportedAttrs(DWORD, ULONG, const TS_ATTRID *) override
		{
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE RequestAttrsAtPosition(LONG, ULONG, const TS_ATTRID *, DWORD) override
		{
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE RequestAttrsTransitioningAtPosition(LONG, ULONG, const TS_ATTRID *, DWORD) override
		{
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE FindNextAttrTransition(LONG, LONG halt, ULONG, const TS_ATTRID *, DWORD, LONG *next_acp, BOOL *found, LONG *found_offset) override
		{
			if (next_acp != nullptr) *next_acp = halt;
			if (found != nullptr) *found = FALSE;
			if (found_offset != nullptr) *found_offset = 0;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE RetrieveRequestedAttrs(ULONG, TS_ATTRVAL *, ULONG *fetched) override
		{
			if (fetched != nullptr) *fetched = 0;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetEndACP(LONG *acp) override
		{
			if (acp == nullptr) return E_INVALIDARG;
			*acp = static_cast<LONG>(get_edit_text().size());
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetActiveView(TsViewCookie *view) override
		{
			if (view == nullptr) return E_INVALIDARG;
			*view = text_store_view;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetACPFromPoint(TsViewCookie, const POINT *, DWORD, LONG *acp) override
		{
			if (acp != nullptr) *acp = 0;
			return E_NOTIMPL;
		}
		HRESULT STDMETHODCALLTYPE GetTextExt(TsViewCookie view, LONG, LONG, RECT *rect, BOOL *clipped) override
		{
			if (rect == nullptr || clipped == nullptr || view != text_store_view)
				return E_INVALIDARG;
			if (!is_locked(TS_LF_READ))
				return TS_E_NOLOCK;
			*clipped = FALSE;
			if (!GetWindowRect(_edit_window, rect))
				return E_FAIL;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetScreenExt(TsViewCookie view, RECT *rect) override
		{
			if (rect == nullptr || view != text_store_view)
				return E_INVALIDARG;
			if (!GetWindowRect(_edit_window, rect))
				return E_FAIL;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetWnd(TsViewCookie view, HWND *window) override
		{
			if (window == nullptr || view != text_store_view)
				return E_INVALIDARG;
			*window = _edit_window;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE InsertTextAtSelection(DWORD flags, const WCHAR *text, ULONG cch, LONG *start, LONG *end, TS_TEXTCHANGE *change) override
		{
			if (!is_locked(TS_LF_READWRITE))
				return TS_E_NOLOCK;
			if (text == nullptr && cch != 0)
				return E_INVALIDARG;
			DWORD old_start = 0, old_end = 0;
			SendMessageW(_edit_window, EM_GETSEL, reinterpret_cast<WPARAM>(&old_start), reinterpret_cast<LPARAM>(&old_end));
			if (start != nullptr) *start = static_cast<LONG>(old_start);
			if (end != nullptr) *end = static_cast<LONG>(old_start + cch);
			if ((flags & TS_IAS_QUERYONLY) != 0)
				return S_OK;
			const std::wstring inserted(text != nullptr ? text : L"", cch);
			const std::wstring current = get_edit_text();
			std::wstring updated = current;
			if (old_end > old_start)
				updated.erase(old_start, old_end - old_start);
			updated.insert(old_start, inserted);
			apply_edit_text(updated, old_start + static_cast<LONG>(cch));
			if (change != nullptr)
			{
				change->acpStart = static_cast<LONG>(old_start);
				change->acpOldEnd = static_cast<LONG>(old_end);
				change->acpNewEnd = old_start + static_cast<LONG>(cch);
			}
			notify_text_change(static_cast<LONG>(old_start), static_cast<LONG>(old_end), static_cast<LONG>(old_start + cch));
			update_composition_text();
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE InsertEmbeddedAtSelection(DWORD, IDataObject *, LONG *, LONG *, TS_TEXTCHANGE *) override
		{
			return E_NOTIMPL;
		}
		void begin_session()
		{
			_composition_before = get_edit_text();
			_composition_baseline_valid = true;
			_session_active = true;
			_composition_active = false;
			if (_on_composition)
				_on_composition(std::wstring());
		}
		void end_session()
		{
			if (_on_composition)
				_on_composition(std::wstring());
			_composition_before.clear();
			_composition_baseline_valid = false;
			_composition_active = false;
			_session_active = false;
		}

		void begin_composition()
		{
			if (_composition_active)
				return;
			if (!_composition_baseline_valid)
			{
				_composition_before = get_edit_text();
				_composition_baseline_valid = true;
			}
			_composition_active = true;
			if (_on_composition)
				_on_composition(std::wstring());
		}
		void end_composition()
		{
			if (!_session_active)
				return;
			const std::wstring after = get_edit_text();
			size_t common = 0;
			while (common < _composition_before.size() && common < after.size() && _composition_before[common] == after[common])
				++common;
			if (after.size() > common && _on_commit)
				_on_commit(after.substr(common));
			if (_on_composition)
				_on_composition(std::wstring());
			_composition_before = after;
			_composition_baseline_valid = true;
			_composition_active = false;
		}
		HRESULT STDMETHODCALLTYPE OnStartComposition(ITfCompositionView *, BOOL *ok) override
		{
			if (ok != nullptr) *ok = TRUE;
			begin_composition();
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE OnUpdateComposition(ITfCompositionView *, ITfRange *) override
		{
			update_composition_text();
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE OnEndComposition(ITfCompositionView *) override
		{
			end_composition();
			return S_OK;
		}

	private:
		bool is_locked(DWORD type) const
		{
			return _locked && (_lock_type & type) != 0;
		}
		std::wstring get_edit_text() const
		{
			const int length = GetWindowTextLengthW(_edit_window);
			if (length <= 0)
				return std::wstring();
			std::vector<wchar_t> buffer(static_cast<size_t>(length) + 1);
			const int copied = GetWindowTextW(_edit_window, buffer.data(), length + 1);
			return std::wstring(buffer.data(), static_cast<size_t>(std::max(copied, 0)));
		}
		void apply_edit_text(const std::wstring &text, LONG selection)
		{
			SendMessageW(_edit_window, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(text.c_str()));
			SendMessageW(_edit_window, EM_SETSEL, selection, selection);
			SetCaretPos(0, 0);
		}
		void update_composition_text()
		{
			if (!_session_active || !_on_composition)
				return;
			const std::wstring after = get_edit_text();
			size_t common = 0;
			while (common < _composition_before.size() && common < after.size() && _composition_before[common] == after[common])
				++common;
			_on_composition(after.size() > common ? after.substr(common) : std::wstring());
		}
		void notify_text_change(LONG start, LONG old_end, LONG new_end)
		{
			if (_sink != nullptr && (_mask & TS_AS_TEXT_CHANGE) != 0)
			{
				TS_TEXTCHANGE change = { start, old_end, new_end };
				_sink->OnTextChange(0, &change);
			}
			if (_sink != nullptr && (_mask & TS_AS_LAYOUT_CHANGE) != 0)
				_sink->OnLayoutChange(TS_LC_CHANGE, text_store_view);
		}

		HWND _edit_window;
		text_callback _on_commit;
		text_callback _on_composition;
		LONG _ref_count = 1;
		ITextStoreACPSink *_sink = nullptr;
		IUnknown *_sink_owner = nullptr;
		DWORD _mask = 0;
		bool _locked = false;
		DWORD _lock_type = 0;
		bool _session_active = false;
		bool _composition_active = false;
		bool _composition_baseline_valid = false;
		std::wstring _composition_before;
	};

	struct ime_tsf_state
	{
		ITfThreadMgr *thread_mgr = nullptr;
		ITfDocumentMgr *document = nullptr;
		ITfDocumentMgr *previous_document = nullptr;
		ITfContext *context = nullptr;
		ITfSource *context_source = nullptr;
		DWORD context_sink_cookie = TF_INVALID_COOKIE;
		TfClientId client_id = 0;
		TfEditCookie edit_cookie = 0;
		overlay_text_store *store = nullptr;
		HMODULE module = nullptr;
		bool free_module = false;
		bool activated = false;
		bool pushed = false;
	};

	static ime_tsf_state *ime_state(void *state)
	{
		return static_cast<ime_tsf_state *>(state);
	}
}


extern "C" HCURSOR WINAPI HookSetCursor(HCURSOR cursor)
{
	static const auto trampoline = reshade::hooks::call(HookSetCursor);
	if (s_overlay_cursor_override.load())
		cursor = LoadCursorW(nullptr, s_overlay_cursor_shape.load() != 0 ? IDC_IBEAM : IDC_ARROW);
	return trampoline(cursor);
}

extern "C" BOOL WINAPI HookClipCursor(const RECT *lpRect);

static BOOL apply_clip_cursor_directly(const RECT *lpRect)
{
	static const auto trampoline = reshade::hooks::is_hooked(ClipCursor) ? reshade::hooks::call(HookClipCursor, ClipCursor) : ClipCursor;
	return trampoline(lpRect);
}

static bool is_foreground_window_owned_by_current_process()
{
	const HWND foreground = GetForegroundWindow();
	if (foreground == nullptr)
		return false;

	DWORD process_id = 0;
	GetWindowThreadProcessId(foreground, &process_id);
	return process_id == GetCurrentProcessId();
}

extern "C" auto WINAPI HookGetKeyState(int vKey) -> SHORT;
extern "C" auto WINAPI HookGetAsyncKeyState(int vKey) -> SHORT;

static_assert(
	reshade::input::key_button_left == VK_LBUTTON &&
	reshade::input::key_button_right == VK_RBUTTON &&
	reshade::input::key_button_middle == VK_MBUTTON &&
	reshade::input::key_button_xbutton1 == VK_XBUTTON1 &&
	reshade::input::key_button_xbutton2 == VK_XBUTTON2 &&
	reshade::input::key_ctrl == VK_CONTROL &&
	reshade::input::key_left_ctrl == VK_LCONTROL &&
	reshade::input::key_right_ctrl == VK_RCONTROL &&
	reshade::input::key_shift == VK_SHIFT &&
	reshade::input::key_left_shift == VK_LSHIFT &&
	reshade::input::key_right_shift == VK_RSHIFT &&
	reshade::input::key_alt == VK_MENU &&
	reshade::input::key_left_alt == VK_LMENU &&
	reshade::input::key_right_alt == VK_RMENU);

bool reshade::input::is_keyboard_layout_german()
{
	return LOBYTE(GetKeyboardLayout(0)) == LANG_GERMAN;
}

void reshade::input::register_window_with_raw_input(window_handle window, bool no_legacy_keyboard, bool no_legacy_mouse)
{
	if (is_uwp_app()) // UWP apps never use legacy input messages
		no_legacy_keyboard = no_legacy_mouse = true;

	assert(window != nullptr);

	const std::unique_lock<std::shared_mutex> lock(s_windows_mutex);

	const auto flags = (no_legacy_keyboard ? 0x1u : 0u) | (no_legacy_mouse ? 0x2u : 0u);
	const auto insert = s_raw_input_windows.emplace(static_cast<HWND>(window), flags);

	if (!insert.second) insert.first->second |= flags;
}

std::shared_ptr<reshade::input> reshade::input::register_window(window_handle window)
{
	assert(window != nullptr);

	DWORD process_id = 0;
	GetWindowThreadProcessId(static_cast<HWND>(window), &process_id);
	if (process_id != GetCurrentProcessId())
	{
		reshade::log::message(reshade::log::level::warning, "Cannot capture input for window %p created by a different process (%lu).", window, process_id);
		return nullptr;
	}

	const std::unique_lock<std::shared_mutex> lock(s_windows_mutex);

	const auto insert = s_windows.emplace(static_cast<HWND>(window), std::weak_ptr<input>());

	if (insert.second || insert.first->second.expired())
	{
#if RESHADE_VERBOSE_LOG
		reshade::log::message(reshade::log::level::debug, "Starting input capture for window %p.", window);
#endif

		const auto instance = std::make_shared<input>(window);
		insert.first->second = instance;

		return instance;
	}
	else
	{
		return insert.first->second.lock();
	}
}

bool reshade::input::handle_window_message(const void *message_data)
{
	assert(message_data != nullptr);

	MSG details = *static_cast<const MSG *>(message_data);

	bool is_mouse_message = details.message >= WM_MOUSEFIRST && details.message <= WM_MOUSELAST;
	bool is_keyboard_message = details.message >= WM_KEYFIRST && details.message <= WM_KEYLAST;
	const bool is_ime_message = details.message == WM_IME_STARTCOMPOSITION ||
		details.message == WM_IME_COMPOSITION || details.message == WM_IME_ENDCOMPOSITION ||
		details.message == WM_IME_CHAR;
	const bool is_ime_state_message = details.message == get_ime_input_message();
	const bool is_ime_position_message = details.message == get_ime_position_message();
	const bool is_overlay_cursor_message = details.message == get_overlay_cursor_message();

	// Ignore messages that are not related to mouse, keyboard, IME or overlay cursor state messages
	if (details.message != WM_INPUT && !is_mouse_message && !is_keyboard_message && !is_ime_message && !is_ime_state_message && !is_ime_position_message && !is_overlay_cursor_message)
		return false;

	// Guard access to windows list against race conditions
	std::unique_lock<std::shared_mutex> lock(s_windows_mutex);

	// Remove any expired entry from the list
	for (auto it = s_windows.begin(); it != s_windows.end();)
		if (it->second.expired())
			it = s_windows.erase(it);
		else
			++it;

	// Look up the window in the list of known input windows
	auto input_window = s_windows.find(details.hwnd);
	const auto raw_input_window = s_raw_input_windows.find(details.hwnd);

	if (input_window == s_windows.end())
	{
		// Walk through the window chain and until an known window is found
		EnumChildWindows(details.hwnd, [](HWND hwnd, LPARAM lparam) -> BOOL {
			auto &input_window = *reinterpret_cast<decltype(s_windows)::iterator *>(lparam);
			// Return true to continue enumeration
			return (input_window = s_windows.find(hwnd)) == s_windows.end();
		}, reinterpret_cast<LPARAM>(&input_window));
	}
	if (input_window == s_windows.end())
	{
		// Some applications handle input in a child window to the main render window.
		// The IME sink is a child EDIT of the game render window.
		HWND ancestor = GetParent(details.hwnd);
		for (unsigned int depth = 0; ancestor != nullptr && depth < 8; ++depth)
		{
			if (const auto ancestor_window = s_windows.find(ancestor); ancestor_window != s_windows.end())
			{
				input_window = ancestor_window;
				break;
			}

			const HWND owner = GetWindow(ancestor, GW_OWNER);
			if (owner == nullptr || owner == ancestor)
				break;
			ancestor = owner;
		}
	}


	if (input_window == s_windows.end() && raw_input_window != s_raw_input_windows.end())
	{
		// Reroute this raw input message to the window with the most rendering
		input_window = std::max_element(s_windows.begin(), s_windows.end(),
			[](auto lhs, auto rhs) { return lhs.second.lock()->_frame_count < rhs.second.lock()->_frame_count; });
	}

	if (input_window == s_windows.end())
		return false;

	const std::shared_ptr<input> input = input_window->second.lock();
	// It may happen that the input was destroyed between the removal of expired entries above and here, so need to abort in this case
	if (input == nullptr)
		return false;

	// At this point we have a shared pointer to the input object and no longer reference any memory from the windows list, so can release the lock
	lock.unlock();

	// Calculate window client mouse position
	ScreenToClient(static_cast<HWND>(input->_window), &details.pt);

	// Prevent input threads from modifying input while it is accessed elsewhere
	const std::unique_lock<std::recursive_mutex> input_lock(input->_mutex);

	if (details.message == get_ime_input_message())
	{
		input->apply_text_input_active(details.wParam != 0);
		return true; // Handled on the window thread and not forwarded to the application
	}
	if (details.message == get_ime_position_message())
	{
		input->apply_text_input_position(static_cast<int>(details.wParam), static_cast<int>(details.lParam));
		return true; // Handled on the window thread and not forwarded to the application
	}
	if (details.message == get_overlay_cursor_message())
	{
		input->apply_overlay_cursor(details.wParam != 0, details.lParam != 0);
		return true; // Handled on the window thread and not forwarded to the application
	}

	const bool is_ime_proxy_message = input->_ime_edit_window != nullptr && details.hwnd == input->_ime_edit_window;

	input->_mouse_position[0] = details.pt.x;
	input->_mouse_position[1] = details.pt.y;

	switch (details.message)
	{
	case WM_INPUT:
		RAWINPUT raw_data;
		if (UINT raw_data_size = sizeof(raw_data);
			GET_RAWINPUT_CODE_WPARAM(details.wParam) != RIM_INPUT || // Ignore all input sink messages (when window is not focused)
			GetRawInputData(reinterpret_cast<HRAWINPUT>(details.lParam), RID_INPUT, &raw_data, &raw_data_size, sizeof(raw_data.header)) == UINT(-1))
			break;
		switch (raw_data.header.dwType)
		{
		case RIM_TYPEMOUSE:
			is_mouse_message = true;

			if (raw_input_window == s_raw_input_windows.end() || (raw_input_window->second & 0x2) == 0)
				break; // Input is already handled (since legacy mouse messages are enabled), so nothing to do here

			if (raw_data.data.mouse.usButtonFlags & RI_MOUSE_LEFT_BUTTON_DOWN)
				input->_keys[VK_LBUTTON] = 0x88;
			else if (raw_data.data.mouse.usButtonFlags & RI_MOUSE_LEFT_BUTTON_UP)
				input->_keys[VK_LBUTTON] = 0x08;
			if (raw_data.data.mouse.usButtonFlags & RI_MOUSE_RIGHT_BUTTON_DOWN)
				input->_keys[VK_RBUTTON] = 0x88;
			else if (raw_data.data.mouse.usButtonFlags & RI_MOUSE_RIGHT_BUTTON_UP)
				input->_keys[VK_RBUTTON] = 0x08;
			if (raw_data.data.mouse.usButtonFlags & RI_MOUSE_MIDDLE_BUTTON_DOWN)
				input->_keys[VK_MBUTTON] = 0x88;
			else if (raw_data.data.mouse.usButtonFlags & RI_MOUSE_MIDDLE_BUTTON_UP)
				input->_keys[VK_MBUTTON] = 0x08;

			if (raw_data.data.mouse.usButtonFlags & RI_MOUSE_BUTTON_4_DOWN)
				input->_keys[VK_XBUTTON1] = 0x88;
			else if (raw_data.data.mouse.usButtonFlags & RI_MOUSE_BUTTON_4_UP)
				input->_keys[VK_XBUTTON1] = 0x08;

			if (raw_data.data.mouse.usButtonFlags & RI_MOUSE_BUTTON_5_DOWN)
				input->_keys[VK_XBUTTON2] = 0x88;
			else if (raw_data.data.mouse.usButtonFlags & RI_MOUSE_BUTTON_5_UP)
				input->_keys[VK_XBUTTON2] = 0x08;

			if (raw_data.data.mouse.usButtonFlags & RI_MOUSE_WHEEL)
				input->_mouse_wheel_delta += static_cast<short>(raw_data.data.mouse.usButtonData) / WHEEL_DELTA;
			break;
		case RIM_TYPEKEYBOARD:
			if (raw_data.data.keyboard.VKey == 0)
				break; // Ignore messages without a valid key code

			is_keyboard_message = true;
			// Do not block key up messages if the key down one was not blocked previously
			if (input->is_blocking_keyboard_input() && (raw_data.data.keyboard.Flags & RI_KEY_BREAK) != 0 && raw_data.data.keyboard.VKey < 0xFF && (input->_keys[raw_data.data.keyboard.VKey] & 0x04) == 0)
				is_keyboard_message = false;

			if (raw_input_window == s_raw_input_windows.end() || (raw_input_window->second & 0x1) == 0)
				break; // Input is already handled by 'WM_KEYDOWN' and friends (since legacy keyboard messages are enabled), so nothing to do here

			// Filter out prefix messages without a key code
			if (raw_data.data.keyboard.VKey < 0xFF)
				input->_keys[raw_data.data.keyboard.VKey] = (raw_data.data.keyboard.Flags & RI_KEY_BREAK) == 0 ? 0x88 : 0x08,
				input->_keys_time[raw_data.data.keyboard.VKey] = details.time;

			// No 'WM_CHAR' messages are sent if legacy keyboard messages are disabled, so need to generate text input manually here
			// Cannot use the ToUnicode function always as it seems to reset dead key state and thus calling it can break subsequent application input, should be fine here though since the application is already explicitly using raw input
			// Since Windows 10 version 1607 this supports the 0x2 flag, which prevents the keyboard state from being changed, so it is not a problem there anymore either way
			if (WCHAR ch[3] = {}; (raw_data.data.keyboard.Flags & RI_KEY_BREAK) == 0 && ToUnicode(raw_data.data.keyboard.VKey, raw_data.data.keyboard.MakeCode, input->_keys, ch, 2, 0x2))
				input->_text_input += ch;
			break;
		}
		break;
	case WM_IME_STARTCOMPOSITION:
		is_keyboard_message = true;
		input->_ime_composing = true;
		if (input->_ime_tsf_state != nullptr)
			ime_state(input->_ime_tsf_state)->store->begin_composition();
		reshade::log::message(reshade::log::level::info, "IME composition started for window %p.", details.hwnd);
		break;
	case WM_IME_COMPOSITION:
		is_keyboard_message = true;
		if ((details.lParam & GCS_RESULTSTR) != 0 && input->_ime_tsf_state == nullptr)
		{
			const HIMC ime_context = ImmGetContext(static_cast<HWND>(details.hwnd));
			if (ime_context != nullptr)
			{
				const LONG result_size = ImmGetCompositionStringW(ime_context, GCS_RESULTSTR, nullptr, 0);
				if (result_size > 0 && (result_size % sizeof(wchar_t)) == 0)
				{
					std::wstring result;
					result.resize(static_cast<size_t>(result_size / sizeof(wchar_t)));
					if (ImmGetCompositionStringW(ime_context, GCS_RESULTSTR, result.data(), result_size) > 0)
					{
						input->_text_input += result;
						input->_ime_result_pending = true;
						reshade::log::message(reshade::log::level::info, "IME composition result received for window %p (%ld UTF-16 units).", details.hwnd, result_size / sizeof(wchar_t));
					}
				}
				ImmReleaseContext(static_cast<HWND>(details.hwnd), ime_context);
			}
		}
		break;
	case WM_IME_ENDCOMPOSITION:
		is_keyboard_message = true;
		input->_ime_composing = false;
		if (input->_ime_tsf_state != nullptr)
			ime_state(input->_ime_tsf_state)->store->end_composition();

		break;
	case WM_IME_CHAR:
		is_keyboard_message = true;
		if (!input->_ime_composing && !input->_ime_result_pending)
			input->_text_input += static_cast<wchar_t>(details.wParam);
		break;
	case WM_CHAR:
		if (!input->_ime_composing && !input->_ime_result_pending)
			input->_text_input += static_cast<wchar_t>(details.wParam);
		break;
	case WM_KEYDOWN:
	case WM_SYSKEYDOWN:
		assert(details.wParam > 0 && details.wParam < std::size(input->_keys));
		if (input->_text_input_active)
			reshade::log::message(reshade::log::level::info,
				"Overlay keydown: message = 0x%x, vk = %u, scan = 0x%x, blocking = %d.",
				details.message, details.wParam, (details.lParam >> 16) & 0xFF, input->is_blocking_keyboard_input());
		input->_keys[details.wParam] = 0x88;
		input->_keys_time[details.wParam] = details.time;
		if (input->is_blocking_keyboard_input())
			input->_keys[details.wParam] |= 0x04;
		break;
	case WM_KEYUP:
	case WM_SYSKEYUP:
		assert(details.wParam > 0 && details.wParam < std::size(input->_keys));
		// Do not block key up messages if the key down one was not blocked previously (so key does not get stuck for the application)
		if (input->is_blocking_keyboard_input() && (input->_keys[details.wParam] & 0x04) == 0)
			is_keyboard_message = false;
		input->_keys[details.wParam] = 0x08;
		input->_keys_time[details.wParam] = details.time;
		break;
	case WM_LBUTTONDOWN:
	case WM_LBUTTONDBLCLK: // Double clicking generates this sequence: WM_LBUTTONDOWN -> WM_LBUTTONUP -> WM_LBUTTONDBLCLK -> WM_LBUTTONUP, so handle it like a normal down
		input->_keys[VK_LBUTTON] = 0x88;
		break;
	case WM_LBUTTONUP:
		input->_keys[VK_LBUTTON] = 0x08;
		break;
	case WM_RBUTTONDOWN:
	case WM_RBUTTONDBLCLK:
		input->_keys[VK_RBUTTON] = 0x88;
		break;
	case WM_RBUTTONUP:
		input->_keys[VK_RBUTTON] = 0x08;
		break;
	case WM_MBUTTONDOWN:
	case WM_MBUTTONDBLCLK:
		input->_keys[VK_MBUTTON] = 0x88;
		break;
	case WM_MBUTTONUP:
		input->_keys[VK_MBUTTON] = 0x08;
		break;
	case WM_MOUSEWHEEL:
		input->_mouse_wheel_delta += GET_WHEEL_DELTA_WPARAM(details.wParam) / WHEEL_DELTA;
		break;
	case WM_XBUTTONDOWN:
		assert(HIWORD(details.wParam) == XBUTTON1 || HIWORD(details.wParam) == XBUTTON2);
		input->_keys[VK_XBUTTON1 + (HIWORD(details.wParam) - XBUTTON1)] = 0x88;
		break;
	case WM_XBUTTONUP:
		assert(HIWORD(details.wParam) == XBUTTON1 || HIWORD(details.wParam) == XBUTTON2);
		input->_keys[VK_XBUTTON1 + (HIWORD(details.wParam) - XBUTTON1)] = 0x08;
		break;
	}

	return !is_ime_proxy_message &&
		((is_mouse_message && input->is_blocking_mouse_input()) || (is_keyboard_message && input->is_blocking_keyboard_input()));
}

void reshade::input::max_mouse_position(unsigned int position[2]) const
{
	RECT rect = {};
	GetClientRect(static_cast<HWND>(_window), &rect);
	position[0] = rect.right;
	position[1] = rect.bottom;
}

void reshade::input::next_frame()
{
	static const auto GetKeyState_trampoline = reshade::hooks::is_hooked(GetKeyState) ? reshade::hooks::call(HookGetKeyState, GetKeyState) : GetKeyState;
	static const auto GetAsyncKeyState_trampoline = reshade::hooks::is_hooked(GetAsyncKeyState) ? reshade::hooks::call(HookGetAsyncKeyState, GetAsyncKeyState) : GetAsyncKeyState;

	_frame_count++;

	// Backup key states from the last processed frame so that state transitions can be identified
	std::copy_n(_keys, 256, _last_keys);

	for (uint8_t &state : _keys)
		state &= ~0x08;

	// Reset any pressed down key states (apart from mouse buttons) that have not been updated for more than 5 seconds
	// Do not check mouse buttons here, since 'GetAsyncKeyState' always returns the state of the physical mouse buttons, not the logical ones in case they were remapped
	// See https://docs.microsoft.com/windows/win32/api/winuser/nf-winuser-getasynckeystate
	// And time is not tracked for mouse buttons anyway
	const DWORD time = GetTickCount();
	for (unsigned int i = 8; i < 256; ++i)
		if ((_keys[i] & 0x80) != 0 &&
			(time - _keys_time[i]) > 5000 &&
			(GetAsyncKeyState_trampoline(i) & 0x8000) == 0)
			(_keys[i] = 0x08);

	_text_input.clear();
	_ime_result_pending = false;
	_mouse_wheel_delta = 0;
	_last_mouse_position[0] = _mouse_position[0];
	_last_mouse_position[1] = _mouse_position[1];

	// Update caps lock state
	_keys[VK_CAPITAL] |= GetKeyState_trampoline(VK_CAPITAL) & 0x1;

	// Update modifier key state
	if ((_keys[VK_MENU] & 0x88) != 0 &&
		(GetKeyState_trampoline(VK_MENU) & 0x8000) == 0)
		(_keys[VK_MENU] = 0x08);

	// Update print screen state (there is no key down message, but the key up one is received via the message queue)
	if ((_keys[VK_SNAPSHOT] & 0x80) == 0 &&
		(GetAsyncKeyState_trampoline(VK_SNAPSHOT) & 0x8000) != 0)
		(_keys[VK_SNAPSHOT] = 0x88),
		(_keys_time[VK_SNAPSHOT] = time);

	// Run through all forms of input blocking for all windows and establish whether any of them are blocking input
	const std::shared_lock<std::shared_mutex> lock(s_windows_mutex);

	s_block_mouse.store(std::any_of(s_windows.cbegin(), s_windows.cend(),
		[](const std::pair<HWND, std::weak_ptr<reshade::input>> &input_window) {
			return !input_window.second.expired() && input_window.second.lock()->is_blocking_mouse_input();
		}));
	s_block_keyboard.store(std::any_of(s_windows.cbegin(), s_windows.cend(),
		[](const std::pair<HWND, std::weak_ptr<reshade::input>> &input_window) {
			return !input_window.second.expired() && input_window.second.lock()->is_blocking_keyboard_input();
		}));
	s_block_cursor_warping.store(std::any_of(s_windows.cbegin(), s_windows.cend(),
		[](const std::pair<HWND, std::weak_ptr<reshade::input>> &input_window) {
			return !input_window.second.expired() && input_window.second.lock()->is_blocking_mouse_cursor_warping();
		}));

	const bool foreground = is_foreground_window_owned_by_current_process();
	if (foreground && !s_was_foreground)
	{
		if (s_block_cursor_warping.load())
		{
			s_clip_cursor_override.store(true);
			apply_clip_cursor_directly(nullptr);
			reshade::log::message(reshade::log::level::info, "Overlay cursor clipping suspended after foreground transition.");
		}
		else if (s_has_clip_cursor)
		{
			s_clip_cursor_override.store(false);
			const BOOL restore_result = apply_clip_cursor_directly(&s_last_clip_cursor);
			RECT actual_clip = {};
			const BOOL actual_result = GetClipCursor(&actual_clip);
			reshade::log::message(reshade::log::level::info,
				"Overlay cursor clipping reapplied after foreground transition requested (%ld,%ld-%ld,%ld), result = %d, actual = (%ld,%ld-%ld,%ld), actual result = %d.",
				s_last_clip_cursor.left, s_last_clip_cursor.top, s_last_clip_cursor.right, s_last_clip_cursor.bottom,
				restore_result, actual_clip.left, actual_clip.top, actual_clip.right, actual_clip.bottom, actual_result);
		}
	}
	s_was_foreground = foreground;
}

void reshade::input::block_mouse_cursor_warping(bool enable)
{
	if (enable)
	{
		if (!_block_cursor_warping)
		{
			if (!s_has_clip_cursor)
			{
				RECT current_clip = {};
				if (GetClipCursor(&current_clip))
				{
					s_last_clip_cursor = current_clip;
					s_has_clip_cursor = true;
				}
			}

			s_clip_cursor_override.store(true);
			reshade::log::message(reshade::log::level::info,
				"Overlay cursor clipping suspended (%ld,%ld-%ld,%ld, saved = %d).",
				s_last_clip_cursor.left, s_last_clip_cursor.top, s_last_clip_cursor.right, s_last_clip_cursor.bottom, s_has_clip_cursor);
		}

		// Some games setup ClipCursor with a tiny area which could make the cursor stay in that area instead of the whole window.
		if (is_foreground_window_owned_by_current_process())
			apply_clip_cursor_directly(nullptr);
	}
	else if (_block_cursor_warping)
	{
		s_clip_cursor_override.store(false);

		if (s_has_clip_cursor && is_foreground_window_owned_by_current_process())
		{
			const BOOL restore_result = apply_clip_cursor_directly(&s_last_clip_cursor);
			RECT actual_clip = {};
			const BOOL actual_result = GetClipCursor(&actual_clip);
			reshade::log::message(reshade::log::level::info,
				"Overlay cursor clipping restored requested (%ld,%ld-%ld,%ld), result = %d, actual = (%ld,%ld-%ld,%ld), actual result = %d.",
				s_last_clip_cursor.left, s_last_clip_cursor.top, s_last_clip_cursor.right, s_last_clip_cursor.bottom,
				restore_result, actual_clip.left, actual_clip.top, actual_clip.right, actual_clip.bottom, actual_result);
		}
		else if (s_has_clip_cursor)
		{
			reshade::log::message(reshade::log::level::info, "Overlay cursor clipping restore skipped because the window is not foreground.");
		}
		else
		{
			reshade::log::message(reshade::log::level::warning, "Overlay cursor clipping could not be restored because no clip rectangle was recorded.");
		}
	}

	_block_cursor_warping = enable;
}

void reshade::input::set_text_input_active(bool active)
{
	const std::unique_lock<std::recursive_mutex> lock(_mutex);

	if (_text_input_active == active)
		return;

	const HWND hwnd = static_cast<HWND>(_window);
	if (PostMessageW(hwnd, get_ime_input_message(), active ? TRUE : FALSE, 0))
		_text_input_active = active;
	else
		reshade::log::message(reshade::log::level::warning, "Failed to post overlay IME state to window %p (error %lu).", hwnd, GetLastError());
}

void reshade::input::set_text_input_position(int x, int y)
{
	const std::unique_lock<std::recursive_mutex> lock(_mutex);

	if (!_text_input_active || (_ime_input_pos_valid && _ime_input_pos_x == x && _ime_input_pos_y == y))
		return;

	const HWND hwnd = static_cast<HWND>(_window);
	if (PostMessageW(hwnd, get_ime_position_message(), static_cast<WPARAM>(x), static_cast<LPARAM>(y)))
	{
		_ime_input_pos_x = x;
		_ime_input_pos_y = y;
		_ime_input_pos_valid = true;
	}
}



void reshade::input::set_overlay_cursor(bool active, bool text_input)
{
	const std::unique_lock<std::recursive_mutex> lock(_mutex);

	if (!active)
	{
		if (!_overlay_cursor_active)
			return;
	}
	else if (_overlay_cursor_active && _overlay_cursor_text_input == text_input)
	{
		// Reapply the cursor shape after the game updates its own cursor.
	}

	const HWND hwnd = static_cast<HWND>(_window);
	if (PostMessageW(hwnd, get_overlay_cursor_message(), active ? TRUE : FALSE, text_input ? TRUE : FALSE))
	{
		_overlay_cursor_active = active;
		_overlay_cursor_text_input = text_input;
	}
	else
	{
		reshade::log::message(reshade::log::level::warning, "Failed to post overlay cursor state to window %p (error %lu).", hwnd, GetLastError());
	}
}

void reshade::input::apply_overlay_cursor(bool active, bool text_input)
{
	if (!active && !_game_cursor_active)
		return;

	if (active)
	{
		if (!_game_cursor_active)
		{
			CURSORINFO cursor_info = {};
			cursor_info.cbSize = sizeof(cursor_info);
			const bool cursor_visible = GetCursorInfo(&cursor_info) && (cursor_info.flags & CURSOR_SHOWING) != 0;
			_saved_game_cursor = cursor_visible ? cursor_info.hCursor : nullptr;
			_overlay_cursor_show_calls = 0;
			if (!cursor_visible)
			{
				int show_result = ShowCursor(TRUE);
				++_overlay_cursor_show_calls;
				while (show_result < 0)
				{
					show_result = ShowCursor(TRUE);
					++_overlay_cursor_show_calls;
				}
			}
			_game_cursor_active = true;
			reshade::log::message(reshade::log::level::info, "Overlay cursor override active (was visible = %d, show calls = %d).", cursor_visible, _overlay_cursor_show_calls);
		}
		_game_cursor_text_input = text_input;
		s_overlay_cursor_override.store(true);
		s_overlay_cursor_shape.store(text_input ? 1 : 0);
		SetCursor(LoadCursorW(nullptr, text_input ? IDC_IBEAM : IDC_ARROW));
	}
	else
	{
		s_overlay_cursor_override.store(false);
		s_overlay_cursor_shape.store(0);

		for (int i = 0; i < _overlay_cursor_show_calls; ++i)
			ShowCursor(FALSE);
		SetCursor(static_cast<HCURSOR>(_saved_game_cursor));
		_saved_game_cursor = nullptr;
		_overlay_cursor_show_calls = 0;
		_game_cursor_text_input = false;
		_game_cursor_active = false;
		reshade::log::message(reshade::log::level::info, "Overlay cursor override restored.");
	}
}


void reshade::input::initialize_ime_tsf()
{
	if (_ime_tsf_state != nullptr)
		return;

	auto *state = new ime_tsf_state();
	state->module = GetModuleHandleW(L"msctf.dll");
	if (state->module == nullptr)
	{
		state->module = LoadLibraryW(L"msctf.dll");
		state->free_module = state->module != nullptr;
	}
	if (state->module == nullptr)
	{
		reshade::log::message(reshade::log::level::warning, "Could not load msctf.dll for the overlay IME text store.");
		delete state;
		return;
	}

	using tf_get_thread_mgr = HRESULT (WINAPI *)(ITfThreadMgr **);
	using tf_create_thread_mgr = HRESULT (WINAPI *)(ITfThreadMgr **);
	const auto get_thread_mgr = reinterpret_cast<tf_get_thread_mgr>(GetProcAddress(state->module, "TF_GetThreadMgr"));
	const auto create_thread_mgr = reinterpret_cast<tf_create_thread_mgr>(GetProcAddress(state->module, "TF_CreateThreadMgr"));

	_ime_tsf_state = state;
	if (get_thread_mgr != nullptr)
		get_thread_mgr(&state->thread_mgr);
	if (state->thread_mgr == nullptr && create_thread_mgr != nullptr)
		create_thread_mgr(&state->thread_mgr);
	if (state->thread_mgr == nullptr)
	{
		reshade::log::message(reshade::log::level::warning, "Could not obtain the thread TSF manager for the overlay IME text store.");
		shutdown_ime_tsf();
		return;
	}

	HRESULT result = state->thread_mgr->Activate(&state->client_id);
	if (FAILED(result))
	{
		reshade::log::message(reshade::log::level::warning, "Could not activate the thread TSF manager (0x%lx).", result);
		shutdown_ime_tsf();
		return;
	}
	state->activated = true;

	state->thread_mgr->GetFocus(&state->previous_document);
	result = state->thread_mgr->CreateDocumentMgr(&state->document);
	if (FAILED(result))
	{
		reshade::log::message(reshade::log::level::warning, "Could not create the overlay TSF document (0x%lx).", result);
		shutdown_ime_tsf();
		return;
	}

	state->store = new overlay_text_store(static_cast<HWND>(_ime_edit_window),
		[this](const std::wstring &text)
		{
			if (text.empty())
				return;
			const std::unique_lock<std::recursive_mutex> lock(_mutex);
			_text_input += text;
			reshade::log::message(reshade::log::level::info, "Overlay TSF committed %zu UTF-16 units.", text.size());
		},
		[this](const std::wstring &text)
		{
			const std::unique_lock<std::recursive_mutex> lock(_mutex);
			_ime_composition = text;
		});
	state->store->begin_session();

	result = state->document->CreateContext(state->client_id, 0, static_cast<ITextStoreACP *>(state->store), &state->context, &state->edit_cookie);
	if (FAILED(result))
	{
		reshade::log::message(reshade::log::level::warning, "Could not create the overlay TSF context (0x%lx).", result);
		shutdown_ime_tsf();
		return;
	}

	result = state->document->Push(state->context);
	if (FAILED(result))
	{
		reshade::log::message(reshade::log::level::warning, "Could not push the overlay TSF context (0x%lx).", result);
		shutdown_ime_tsf();
		return;
	}
	state->pushed = true;

	if (SUCCEEDED(state->context->QueryInterface(__uuidof(ITfSource), reinterpret_cast<void **>(&state->context_source))))
	{
		if (FAILED(state->context_source->AdviseSink(__uuidof(ITfContextOwnerCompositionSink), static_cast<IUnknown *>(static_cast<ITfContextOwnerCompositionSink *>(state->store)), &state->context_sink_cookie)))
		{
			state->context_source->Release();
			state->context_source = nullptr;
			state->context_sink_cookie = TF_INVALID_COOKIE;
		}
	}

	result = state->thread_mgr->SetFocus(state->document);
	if (FAILED(result))
	{
		reshade::log::message(reshade::log::level::warning, "Could not focus the overlay TSF document (0x%lx).", result);
		shutdown_ime_tsf();
		return;
	}

	reshade::log::message(reshade::log::level::info,
		"Overlay TSF text store ready: client = %u, document = %p, context = %p.",
		state->client_id, state->document, state->context);
}

void reshade::input::shutdown_ime_tsf()
{
	auto *state = ime_state(_ime_tsf_state);
	if (state == nullptr)
		return;

	if (state->context != nullptr)
	{
		if (state->context_source != nullptr)
		{
			if (state->context_sink_cookie != TF_INVALID_COOKIE)
				state->context_source->UnadviseSink(state->context_sink_cookie);
			state->context_source->Release();
			state->context_source = nullptr;
		}

		ITfContextOwnerCompositionServices *composition_services = nullptr;
		if (SUCCEEDED(state->context->QueryInterface(__uuidof(ITfContextOwnerCompositionServices), reinterpret_cast<void **>(&composition_services))))
		{
			composition_services->TerminateComposition(nullptr);
			composition_services->Release();
		}
		state->context->Release();
		state->context = nullptr;
	}

	if (state->thread_mgr != nullptr)
		state->thread_mgr->SetFocus(state->previous_document);
	if (state->document != nullptr)
	{
		if (state->pushed)
			state->document->Pop(TF_POPF_ALL);
		state->document->Release();
		state->document = nullptr;
	}
	if (state->previous_document != nullptr)
	{
		state->previous_document->Release();
		state->previous_document = nullptr;
	}
	if (state->store != nullptr)
	{
		state->store->end_session();
		state->store->Release();
		state->store = nullptr;
	}
	if (state->thread_mgr != nullptr)
	{
		if (state->activated)
			state->thread_mgr->Deactivate();
		state->thread_mgr->Release();
		state->thread_mgr = nullptr;
	}
	if (state->module != nullptr && state->free_module)
		FreeLibrary(state->module);
	delete state;
	_ime_tsf_state = nullptr;
}
void reshade::input::apply_text_input_position(int x, int y)
{

	const HWND edit_window = static_cast<HWND>(_ime_edit_window);
	if (edit_window == nullptr)
		return;

	// SetWindowPos on a child uses coordinates relative to the game client.
	SetWindowPos(edit_window, nullptr, x, y, 256, 1,
		SWP_NOACTIVATE | SWP_NOZORDER);

	POINT screen_position = { x, y };
	if (!ClientToScreen(static_cast<HWND>(_window), &screen_position))
		return;
	if (GetWindowTextLengthW(edit_window) == 0)
		SetWindowTextW(edit_window, L" ");
	const int text_length = GetWindowTextLengthW(edit_window);
	SendMessageW(edit_window, EM_SETSEL, text_length, text_length);
	SetCaretPos(0, 0);

	HIMC ime_context = ImmGetContext(edit_window);
	if (ime_context == nullptr && ImmAssociateContextEx(edit_window, nullptr, IACE_DEFAULT | IACE_IGNORENOCONTEXT))
		ime_context = ImmGetContext(edit_window);

	if (ime_context == nullptr)
	{
		reshade::log::message(reshade::log::level::warning,
			"Overlay IME edit has no input context: window = %p, edit = %p.", static_cast<HWND>(_window), edit_window);
		return;
	}

	COMPOSITIONFORM composition_form = {};
	composition_form.dwStyle = CFS_FORCE_POSITION;
	composition_form.ptCurrentPos = screen_position;
	const BOOL composition_set = ImmSetCompositionWindow(ime_context, &composition_form);

	CANDIDATEFORM candidate_form = {};
	candidate_form.dwStyle = CFS_CANDIDATEPOS;
	candidate_form.ptCurrentPos = screen_position;
	const BOOL candidate_set = ImmSetCandidateWindow(ime_context, &candidate_form);

	reshade::log::message(reshade::log::level::info,
		"Overlay IME edit: client = (%d, %d), screen = (%ld, %ld), composition = %d, candidate = %d.",
		x, y, screen_position.x, screen_position.y, composition_set, candidate_set);

	ImmReleaseContext(edit_window, ime_context);
}
void reshade::input::apply_text_input_active(bool active)
{
	const HWND hwnd = static_cast<HWND>(_window);

	if (active)
	{
		_ime_composition.clear();
		HWND edit_window = static_cast<HWND>(_ime_edit_window);

		if (edit_window == nullptr)
		{
			edit_window = CreateWindowExW(
				WS_EX_LAYERED | WS_EX_TRANSPARENT,
				L"EDIT",
				L" ",
				WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | ES_LEFT | ES_AUTOHSCROLL,
				-10000, -10000, 256, 1,
				hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);

			if (edit_window != nullptr)
			{
				SetLayeredWindowAttributes(edit_window, 0, 0, LWA_ALPHA);
				SetWindowPos(edit_window, nullptr, -10000, -10000, 256, 1, SWP_NOACTIVATE | SWP_NOZORDER);
				SendMessageW(edit_window, EM_SETSEL, 1, 1);
				SetCaretPos(0, 0);
				_ime_edit_window = edit_window;
			}
			else
			{
				reshade::log::message(reshade::log::level::warning,
					"Failed to create overlay IME edit window (error %lu).", GetLastError());
			}
		}

		if (edit_window != nullptr)
		{
			if (GetWindowTextLengthW(edit_window) == 0)
			{
				SetWindowTextW(edit_window, L" ");
				SendMessageW(edit_window, EM_SETSEL, 1, 1);
				SetCaretPos(0, 0);
			}

			_previous_focus = GetFocus();
			const HWND focus_result = SetFocus(edit_window);
			s_active_ime_edit_window.store(GetFocus() == edit_window ? edit_window : nullptr);
			initialize_ime_tsf();

			HIMC ime_context = ImmGetContext(edit_window);
			if (ime_context == nullptr && ImmAssociateContextEx(edit_window, nullptr, IACE_DEFAULT | IACE_IGNORENOCONTEXT))
				ime_context = ImmGetContext(edit_window);

			BOOL open_status = FALSE;
			if (ime_context != nullptr)
			{
				open_status = ImmSetOpenStatus(ime_context, TRUE);
				ImmReleaseContext(edit_window, ime_context);
			}

			reshade::log::message(reshade::log::level::info,
				"Overlay IME edit focus: window = %p, edit = %p, previous focus = %p, set focus result = %p, context = %p, open result = %d.",
				hwnd, edit_window, _previous_focus, focus_result, ime_context, open_status);
		}
	}
	else
	{
		s_active_ime_edit_window.store(nullptr);
		shutdown_ime_tsf();

		const HWND edit_window = static_cast<HWND>(_ime_edit_window);

		if (edit_window != nullptr)
		{
			if (GetFocus() == edit_window)
			{
				HWND restore_focus = static_cast<HWND>(_previous_focus);
				if (restore_focus == nullptr || !IsWindow(restore_focus))
					restore_focus = hwnd;
				SetFocus(restore_focus);
			}

			SendMessageW(edit_window, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L""));
		}

		_previous_focus = nullptr;
		_ime_input_pos_valid = false;
		_ime_composition.clear();
	}
}
bool reshade::input::is_blocking_any_mouse_input(window_handle target)
{
	if (target != nullptr)
	{
		const std::shared_lock<std::shared_mutex> lock(s_windows_mutex);

		return std::any_of(s_windows.cbegin(), s_windows.cend(),
			[target](const std::pair<HWND, std::weak_ptr<input>> &input_window) {
				return !input_window.second.expired() && input_window.first == target && input_window.second.lock()->is_blocking_mouse_input();
			});
	}

	return s_block_mouse.load();
}
bool reshade::input::is_blocking_any_keyboard_input(window_handle target)
{
	if (target != nullptr)
	{
		const std::shared_lock<std::shared_mutex> lock(s_windows_mutex);

		return std::any_of(s_windows.cbegin(), s_windows.cend(),
			[target](const std::pair<HWND, std::weak_ptr<input>> &input_window) {
				return !input_window.second.expired() && input_window.first == target && input_window.second.lock()->is_blocking_keyboard_input();
			});
	}

	return s_block_keyboard.load();
}
bool reshade::input::is_blocking_any_mouse_cursor_warping()
{
	return s_block_cursor_warping.load();
}

extern "C" BOOL WINAPI HookGetMessageA(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax)
{
#ifndef RESHADE_TEST_APPLICATION
	DWORD mask = QS_ALLINPUT;
	if (wMsgFilterMin != 0 || wMsgFilterMax != 0)
	{
		mask = QS_POSTMESSAGE | QS_SENDMESSAGE;
		if (wMsgFilterMin <= WM_KEYLAST && wMsgFilterMax >= WM_KEYFIRST)
			mask |= QS_KEY;
		if ((wMsgFilterMin <= WM_MOUSELAST &&
			 wMsgFilterMax >= WM_MOUSEFIRST) ||
			(wMsgFilterMin <= WM_MOUSELAST + WM_NCMOUSEMOVE - WM_MOUSEMOVE &&
			 wMsgFilterMax >= WM_MOUSEFIRST + WM_NCMOUSEMOVE - WM_MOUSEMOVE))
			mask |= QS_MOUSE;
		if (wMsgFilterMin <= WM_TIMER && wMsgFilterMax >= WM_TIMER)
			mask |= QS_TIMER;
		if (wMsgFilterMin <= WM_PAINT && wMsgFilterMax >= WM_PAINT)
			mask |= QS_PAINT;
		if (wMsgFilterMin <= WM_HOTKEY && wMsgFilterMax >= WM_HOTKEY)
			mask |= QS_HOTKEY;
		if (wMsgFilterMin <= WM_INPUT && wMsgFilterMax >= WM_INPUT)
			mask |= QS_RAWINPUT;
	}

	// Implement 'GetMessage' with an additional trigger event (see also DLL_PROCESS_DETACH in dllmain.cpp for more explanation)
	while (!PeekMessageA(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, PM_REMOVE))
	{
		assert(g_exit_event != nullptr);

		if (MsgWaitForMultipleObjects(1, &g_exit_event, FALSE, INFINITE, mask) != (WAIT_OBJECT_0 + 1))
		{
			// Clear message structure, so application does not process it
			std::memset(lpMsg, 0, sizeof(MSG));
			// Do not return an error (-1), since this causes WPF to throw an exception
			return 1;
		}
	}
#else
	static const auto trampoline = reshade::hooks::call(HookGetMessageA);
	const BOOL result = trampoline(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax);
	if (result < 0) // If there is an error, the return value is negative (https://docs.microsoft.com/windows/win32/api/winuser/nf-winuser-getmessage)
		return result;

	assert(lpMsg != nullptr);

	if (lpMsg->hwnd != nullptr && reshade::input::handle_window_message(lpMsg))
	{
		// We still want 'WM_CHAR' messages, so translate message
		TranslateMessage(lpMsg);

		// Change message so it is ignored by the recipient window
		lpMsg->message = WM_NULL;
	}
#endif

	return lpMsg->message != WM_QUIT;
}
extern "C" BOOL WINAPI HookGetMessageW(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax)
{
#ifndef RESHADE_TEST_APPLICATION
	DWORD mask = QS_ALLINPUT;
	if (wMsgFilterMin != 0 || wMsgFilterMax != 0)
	{
		mask = QS_POSTMESSAGE | QS_SENDMESSAGE;
		if (wMsgFilterMin <= WM_KEYLAST && wMsgFilterMax >= WM_KEYFIRST)
			mask |= QS_KEY;
		if ((wMsgFilterMin <= WM_MOUSELAST &&
			 wMsgFilterMax >= WM_MOUSEFIRST) ||
			(wMsgFilterMin <= WM_MOUSELAST + WM_NCMOUSEMOVE - WM_MOUSEMOVE &&
			 wMsgFilterMax >= WM_MOUSEFIRST + WM_NCMOUSEMOVE - WM_MOUSEMOVE))
			mask |= QS_MOUSE;
		if (wMsgFilterMin <= WM_TIMER && wMsgFilterMax >= WM_TIMER)
			mask |= QS_TIMER;
		if (wMsgFilterMin <= WM_PAINT && wMsgFilterMax >= WM_PAINT)
			mask |= QS_PAINT;
		if (wMsgFilterMin <= WM_HOTKEY && wMsgFilterMax >= WM_HOTKEY)
			mask |= QS_HOTKEY;
		if (wMsgFilterMin <= WM_INPUT && wMsgFilterMax >= WM_INPUT)
			mask |= QS_RAWINPUT;
	}

	while (!PeekMessageW(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, PM_REMOVE))
	{
		assert(g_exit_event != nullptr);

		if (MsgWaitForMultipleObjects(1, &g_exit_event, FALSE, INFINITE, mask) != (WAIT_OBJECT_0 + 1))
		{
			std::memset(lpMsg, 0, sizeof(MSG));
			return 1;
		}
	}
#else
	static const auto trampoline = reshade::hooks::call(HookGetMessageW);
	const BOOL result = trampoline(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax);
	if (result < 0)
		return result;

	assert(lpMsg != nullptr);

	if (lpMsg->hwnd != nullptr && reshade::input::handle_window_message(lpMsg))
	{
		// We still want 'WM_CHAR' messages, so translate message
		TranslateMessage(lpMsg);

		// Change message so it is ignored by the recipient window
		lpMsg->message = WM_NULL;
	}
#endif

	return lpMsg->message != WM_QUIT;
}
extern "C" BOOL WINAPI HookPeekMessageA(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax, UINT wRemoveMsg)
{
	static const auto trampoline = reshade::hooks::call(HookPeekMessageA);
	if (!trampoline(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg) || lpMsg == nullptr)
		return FALSE;

	if (lpMsg->hwnd != nullptr && (wRemoveMsg & PM_REMOVE) != 0 && reshade::input::handle_window_message(lpMsg))
	{
		// We still want 'WM_CHAR' messages, so translate message
		TranslateMessage(lpMsg);

		// Change message so it is ignored by the recipient window
		lpMsg->message = WM_NULL;
	}

	return TRUE;
}
extern "C" BOOL WINAPI HookPeekMessageW(LPMSG lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax, UINT wRemoveMsg)
{
	static const auto trampoline = reshade::hooks::call(HookPeekMessageW);
	if (!trampoline(lpMsg, hWnd, wMsgFilterMin, wMsgFilterMax, wRemoveMsg) || lpMsg == nullptr)
		return FALSE;

	if (lpMsg->hwnd != nullptr && (wRemoveMsg & PM_REMOVE) != 0 && reshade::input::handle_window_message(lpMsg))
	{
		// We still want 'WM_CHAR' messages, so translate message
		TranslateMessage(lpMsg);

		// Change message so it is ignored by the recipient window
		lpMsg->message = WM_NULL;
	}

	return TRUE;
}

extern "C" BOOL WINAPI HookPostMessageA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
	// Do not allow mouse movement simulation while we block input
	if (reshade::input::is_blocking_any_mouse_input(hWnd) && Msg == WM_MOUSEMOVE)
		return TRUE;

	static const auto trampoline = reshade::hooks::call(HookPostMessageA);
	return trampoline(hWnd, Msg, wParam, lParam);
}
extern "C" BOOL WINAPI HookPostMessageW(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam)
{
	if (reshade::input::is_blocking_any_mouse_input(hWnd) && Msg == WM_MOUSEMOVE)
		return TRUE;

	static const auto trampoline = reshade::hooks::call(HookPostMessageW);
	return trampoline(hWnd, Msg, wParam, lParam);
}

extern "C" BOOL WINAPI HookRegisterRawInputDevices(PCRAWINPUTDEVICE pRawInputDevices, UINT uiNumDevices, UINT cbSize)
{
#if RESHADE_VERBOSE_LOG
	reshade::log::message(
		reshade::log::level::debug,
		"Redirecting RegisterRawInputDevices(pRawInputDevices = %p, uiNumDevices = %u, cbSize = %u) ...",
		pRawInputDevices, uiNumDevices, cbSize);
#endif

	for (UINT i = 0; i < uiNumDevices; ++i)
	{
		const RAWINPUTDEVICE &device = pRawInputDevices[i];

#if RESHADE_VERBOSE_LOG
		reshade::log::message(reshade::log::level::debug, "> Dumping device registration at index %u:", i);
		reshade::log::message(reshade::log::level::debug, "  +-----------------------------------------+-----------------------------------------+");
		reshade::log::message(reshade::log::level::debug, "  | Parameter                               | Value                                   |");
		reshade::log::message(reshade::log::level::debug, "  +-----------------------------------------+-----------------------------------------+");
		reshade::log::message(reshade::log::level::debug, "  | UsagePage                               | %-39hu |", device.usUsagePage);
		reshade::log::message(reshade::log::level::debug, "  | Usage                                   | %-39hu |", device.usUsage);
		reshade::log::message(reshade::log::level::debug, "  | Flags                                   | %-39lu |", device.dwFlags);
		reshade::log::message(reshade::log::level::debug, "  | TargetWindow                            | %-39p |", device.hwndTarget);
		reshade::log::message(reshade::log::level::debug, "  +-----------------------------------------+-----------------------------------------+");
#endif

		if (device.usUsagePage != 1 || device.hwndTarget == nullptr)
			continue;

		reshade::input::register_window_with_raw_input(device.hwndTarget, device.usUsage == 0x06 && (device.dwFlags & RIDEV_NOLEGACY) != 0, device.usUsage == 0x02 && (device.dwFlags & RIDEV_NOLEGACY) != 0);
	}

	static const auto trampoline = reshade::hooks::call(HookRegisterRawInputDevices);
	if (!trampoline(pRawInputDevices, uiNumDevices, cbSize))
	{
		reshade::log::message(reshade::log::level::warning, "RegisterRawInputDevices failed with error code %lu.", GetLastError());
		return FALSE;
	}

	return TRUE;
}

extern "C" BOOL WINAPI HookClipCursor(const RECT *lpRect)
{
	const bool block_cursor = s_clip_cursor_override.load();

	if (lpRect != nullptr)
	{
		const bool changed = !s_has_clip_cursor || s_last_clip_cursor.left != lpRect->left || s_last_clip_cursor.top != lpRect->top || s_last_clip_cursor.right != lpRect->right || s_last_clip_cursor.bottom != lpRect->bottom;
		// Zero-width/height rectangles are valid for games that lock the cursor to a point.
		s_last_clip_cursor = *lpRect;
		s_has_clip_cursor = true;
		if (changed)
			reshade::log::message(reshade::log::level::info,
				"Game ClipCursor set (%ld,%ld-%ld,%ld).",
				lpRect->left, lpRect->top, lpRect->right, lpRect->bottom);
	}
	else if (!block_cursor)
	{
		if (s_has_clip_cursor)
			reshade::log::message(reshade::log::level::info, "Game ClipCursor cleared.");
		s_last_clip_cursor = RECT {};
		s_has_clip_cursor = false;
	}

	if (block_cursor)
		// Some applications clip the mouse cursor, so disable that while we want full control over mouse input.
		lpRect = nullptr;

	static const auto trampoline = reshade::hooks::call(HookClipCursor);
	return trampoline(lpRect);
}

extern "C" BOOL WINAPI HookSetCursorPosition(int X, int Y)
{
	s_last_cursor_position.x = X;
	s_last_cursor_position.y = Y;

	if (reshade::input::is_blocking_any_mouse_cursor_warping())
		return TRUE;

	static const auto trampoline = reshade::hooks::call(HookSetCursorPosition);
	return trampoline(X, Y);
}
extern "C" BOOL WINAPI HookGetCursorPosition(LPPOINT lpPoint)
{
	if (reshade::input::is_blocking_any_mouse_input())
	{
		assert(lpPoint != nullptr);

		*lpPoint = s_last_cursor_position;

		return TRUE;
	}

	static const auto trampoline = reshade::hooks::call(HookGetCursorPosition);
	const BOOL result = trampoline(lpPoint);
	if (result)
	{
		assert(lpPoint != nullptr);

		// Update position in case it is not overridden via 'SetCursorPos'
		s_last_cursor_position = *lpPoint;
	}

	return result;
}

extern "C" auto WINAPI HookGetKeyState(int vKey) -> SHORT
{
	// Valid keyboard keys are between 8 and 255
	if ((vKey & 0xF8) != 0)
	{
		if (reshade::input::is_blocking_any_keyboard_input() && !is_overlay_ime_input_focused())
			return 0;
	}
	else if (vKey >= VK_LBUTTON && vKey <= VK_XBUTTON2)
	{
		// Some games use this API for mouse buttons
		if (reshade::input::is_blocking_any_mouse_input())
			return 0;
	}

	static const auto trampoline = reshade::hooks::call(HookGetKeyState);
	return trampoline(vKey);
}
extern "C" auto WINAPI HookGetAsyncKeyState(int vKey) -> SHORT
{
	// Valid keyboard keys are between 8 and 255
	if ((vKey & 0xF8) != 0)
	{
		if (reshade::input::is_blocking_any_keyboard_input() && !is_overlay_ime_input_focused())
			return 0;
	}
	else if (vKey >= VK_LBUTTON && vKey <= VK_XBUTTON2)
	{
		// Some games use this API for mouse buttons
		if (reshade::input::is_blocking_any_mouse_input())
			return 0;
	}

	static const auto trampoline = reshade::hooks::call(HookGetAsyncKeyState);
	return trampoline(vKey);
}
extern "C" BOOL WINAPI HookGetKeyboardState(PBYTE lpKeyState)
{
	static const auto trampoline = reshade::hooks::call(HookGetKeyboardState);
	const BOOL result = trampoline(lpKeyState);
	if (result)
	{
		if (reshade::input::is_blocking_any_mouse_input())
			std::memset(lpKeyState, 0, 7);
		if (reshade::input::is_blocking_any_keyboard_input() && !is_overlay_ime_input_focused())
			std::memset(lpKeyState + 7, 0, 256 - 7);
	}

	return result;
}

// This variant of raw input does not use 'WM_INPUT' messages, so a hook is necessary to block these inputs
extern "C" UINT WINAPI HookGetRawInputBuffer(PRAWINPUT pData, PUINT pcbSize, UINT cbSizeHeader)
{
	static const auto trampoline = reshade::hooks::call(HookGetRawInputBuffer);
	const UINT result = trampoline(pData, pcbSize, cbSizeHeader);
	// This is a high throughput API (i.e. 8 kHz mouse polling), so need a fast path to exit
	if (result == static_cast<UINT>(-1) || pData == nullptr || *pcbSize == 0 || !(reshade::input::is_blocking_any_mouse_input() || reshade::input::is_blocking_any_keyboard_input()))
		return result;

	using QWORD = UINT64;

	for (UINT i = 0; i < result; ++i, pData = NEXTRAWINPUTBLOCK(pData))
	{
		switch (pData->header.dwType)
		{
		case RIM_TYPEMOUSE:
			if (reshade::input::is_blocking_any_mouse_input())
			{
				pData->header.hDevice = nullptr;
				pData->header.wParam = RIM_INPUTSINK;

				// Zero mouse data, to ensure ignore input is ignored even if 'RIM_INPUTSINK' is not respected
				std::memset(&pData->data.mouse, 0, pData->header.dwSize - sizeof(RAWINPUTHEADER));
			}
			break;
		case RIM_TYPEKEYBOARD:
			if (reshade::input::is_blocking_any_keyboard_input())
			{
				// Supplying an invalid device will early-out SDL before it calls HID APIs to try and get an input report that we don't want it to see
				pData->header.hDevice = nullptr;
				// Most engines will honor the input sink state
				pData->header.wParam = RIM_INPUTSINK;

				if (0 == (pData->data.keyboard.Flags & RI_KEY_BREAK))
				{
					// Fake a key up message
					pData->data.keyboard.Flags |= RI_KEY_BREAK;
					pData->data.keyboard.VKey = 0;
				}
			}
			break;
		}
	}

	return result;
}

#include <concurrent_unordered_map.h>

static concurrency::concurrent_unordered_map<UINT64, std::pair<HHOOK, HOOKPROC>> s_windows_hooks;

template <DWORD hook_id, bool(*is_blocking_input)(reshade::input::window_handle)>
static LRESULT CALLBACK handle_windows_hook(int nCode, WPARAM wParam, LPARAM lParam)
{
	if ((nCode == HC_ACTION || nCode == HC_NOREMOVE) && !is_blocking_input(nullptr))
	{
		const UINT64 global_lookup_key = (static_cast<UINT64>(hook_id) << 32);
		const UINT64 thread_lookup_key = GetCurrentThreadId() | global_lookup_key;

		// Look up original hook function for the current thread and hook type
		if (const auto it = s_windows_hooks.find(thread_lookup_key);
			it != s_windows_hooks.end())
		{
			const HOOKPROC orig_hook_proc = it->second.second;
			// A non-zero result value prevents the system from passing the message to the target window procedure
			// In that case our 'GetMessage' and 'PeekMessage' hooks will not receive them, so ignore that result and continue with the hook chain instead below
			if (orig_hook_proc(nCode, wParam, lParam) == 0)
				return 0;
		}

		// Alternatively look up global hook function for this hook type (registered for thread ID zero)
		if (const auto it = s_windows_hooks.find(global_lookup_key);
			it != s_windows_hooks.end())
		{
			const HOOKPROC orig_hook_proc = it->second.second;
			if (orig_hook_proc(nCode, wParam, lParam) == 0)
				return 0;
		}
	}

	// Bypass the original hook function and continue with the hook chain
	return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

extern "C" HHOOK WINAPI HookSetWindowsHookExA(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD dwThreadId)
{
#if RESHADE_VERBOSE_LOG
	reshade::log::message(reshade::log::level::info, "Redirecting SetWindowsHookExA(idHook = %d, lpfn = %p, hmod = %p, dwThreadId = %lu) ...", idHook, lpfn, hmod, dwThreadId);
#endif

	HOOKPROC orig_hook_proc = lpfn;
	const UINT64 thread_lookup_key = dwThreadId | (static_cast<UINT64>(idHook) << 32);

	if (const auto it = s_windows_hooks.find(thread_lookup_key);
		it == s_windows_hooks.end() || it->second.first == nullptr)
	{
		switch (idHook)
		{
		case WH_MOUSE:
			lpfn = &handle_windows_hook<WH_MOUSE, reshade::input::is_blocking_any_mouse_input>;
			break;
		case WH_MOUSE_LL:
			lpfn = &handle_windows_hook<WH_MOUSE_LL, reshade::input::is_blocking_any_mouse_input>;
			break;
		case WH_KEYBOARD:
			lpfn = &handle_windows_hook<WH_KEYBOARD, reshade::input::is_blocking_any_keyboard_input>;
			break;
		case WH_KEYBOARD_LL:
			lpfn = &handle_windows_hook<WH_KEYBOARD_LL, reshade::input::is_blocking_any_keyboard_input>;
			break;
		}
	}
	else
	{
#if RESHADE_VERBOSE_LOG
		reshade::log::message(reshade::log::level::warning, "Windows hook function of type %d was already registered for thread %lu.", idHook, dwThreadId);
#endif
	}

	static const auto trampoline = reshade::hooks::call(HookSetWindowsHookExA);
	const HHOOK result = trampoline(idHook, lpfn, hmod, dwThreadId);

	if (result != nullptr && lpfn != orig_hook_proc)
	{
#if RESHADE_VERBOSE_LOG
		reshade::log::message(reshade::log::level::info, "Windows hook function of type %d registered for thread %lu.", idHook, dwThreadId);
#endif

		s_windows_hooks[thread_lookup_key] = std::make_pair(result, orig_hook_proc);
	}

	return result;
}
extern "C" HHOOK WINAPI HookSetWindowsHookExW(int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD dwThreadId)
{
#if RESHADE_VERBOSE_LOG
	reshade::log::message(reshade::log::level::info, "Redirecting SetWindowsHookExW(idHook = %d, lpfn = %p, hmod = %p, dwThreadId = %lu) ...", idHook, lpfn, hmod, dwThreadId);
#endif

	HOOKPROC orig_hook_proc = lpfn;
	const UINT64 thread_lookup_key = dwThreadId | (static_cast<UINT64>(idHook) << 32);

	if (const auto it = s_windows_hooks.find(thread_lookup_key);
		it == s_windows_hooks.end() || it->second.first == nullptr)
	{
		switch (idHook)
		{
		case WH_MOUSE:
			lpfn = &handle_windows_hook<WH_MOUSE, reshade::input::is_blocking_any_mouse_input>;
			break;
		case WH_MOUSE_LL:
			lpfn = &handle_windows_hook<WH_MOUSE_LL, reshade::input::is_blocking_any_mouse_input>;
			break;
		case WH_KEYBOARD:
			lpfn = &handle_windows_hook<WH_KEYBOARD, reshade::input::is_blocking_any_keyboard_input>;
			break;
		case WH_KEYBOARD_LL:
			lpfn = &handle_windows_hook<WH_KEYBOARD_LL, reshade::input::is_blocking_any_keyboard_input>;
			break;
		}
	}
	else
	{
#if RESHADE_VERBOSE_LOG
		reshade::log::message(reshade::log::level::warning, "Windows hook function of type %d was already registered for thread %lu.", idHook, dwThreadId);
#endif
	}

	static const auto trampoline = reshade::hooks::call(HookSetWindowsHookExW);
	const HHOOK result = trampoline(idHook, lpfn, hmod, dwThreadId);

	if (result != nullptr && lpfn != orig_hook_proc)
	{
#if RESHADE_VERBOSE_LOG
		reshade::log::message(reshade::log::level::info, "Windows hook function of type %d registered for thread %lu.", idHook, dwThreadId);
#endif

		s_windows_hooks[thread_lookup_key] = std::make_pair(result, orig_hook_proc);
	}

	return result;
}
extern "C" BOOL  WINAPI HookUnhookWindowsHookEx(HHOOK hhk)
{
#if RESHADE_VERBOSE_LOG
	reshade::log::message(reshade::log::level::info, "Redirecting UnhookWindowsHookEx(hhk = %p) ...", hhk);
#endif

	for (const std::pair<UINT64, std::pair<HHOOK, HOOKPROC>> &hook : s_windows_hooks)
	{
		if (hook.second.first == hhk)
		{
#if RESHADE_VERBOSE_LOG
			reshade::log::message(reshade::log::level::info, "Windows hook function of type %d unregistered for thread %lu.", static_cast<int>(hook.first >> 32), static_cast<DWORD>(hook.first & 0xFFFFFFFF));
#endif

			s_windows_hooks[hook.first] = std::make_pair(nullptr, nullptr);
			break;
		}
	}

	static const auto trampoline = reshade::hooks::call(HookUnhookWindowsHookEx);
	return trampoline(hhk);
}
