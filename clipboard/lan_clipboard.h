/**
 * @file lan_clipboard.h
 * @brief Shares the clipboard between two Windows PCs, sending contents only when they are pasted.
 *
 * Both ends run the same Engine over a private byte stream. When something is copied, the other end is told only
 * which kinds of data exist (an "offer"). It puts empty placeholders on its own clipboard, and asks for the
 * contents when a program there reads them. The end that owns the data can refuse: `Callbacks::may_send` lets
 * Moonlight answer only right after the person pasted.
 *
 * Everything received is untrusted. Files are requested by their position in a list the owner made, never by
 * path, and received file names are cleaned before Windows sees them.
 *
 * Kept as one header because it is built with MinGW (Sunshine's helper) and MSVC (Moonlight).
 */
#pragma once

#ifndef NOMINMAX
  #define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <shldisp.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace lan_clipboard {
  using Bytes = std::vector<uint8_t>;

  enum Kind : uint8_t { Text, Html, Rtf, Image, Png, Files, KindCount };

  enum class Message : uint8_t {
    Offer = 1,  ///< offer, kinds: what the sender's clipboard holds now (0: nothing we can share)
    Get,  ///< request, offer, kind
    GetFile,  ///< request, offer, index, offset, length
    Data,  ///< request, ok, contents
    Drop,  ///< offer: files were dropped on the stream window; drop them at the pointer
    DragOut,  ///< (nothing): the pointer left the stream window with its button down; is a file being dragged?
    DragOffer,  ///< offer: yes, and these are the files (0: no)
  };

  constexpr uint32_t max_frame = 256u * 1024 * 1024;
  constexpr uint32_t file_chunk = 1024 * 1024;
  constexpr size_t max_files = 50000;

  class Writer {
  public:
    explicit Writer(Message type) {
      put<uint32_t>(0);
      put(static_cast<uint8_t>(type));
    }

    template<class T>
    Writer &put(T value) {
      return put(&value, sizeof(value));
    }

    Writer &put(const void *data, size_t size) {
      auto p = static_cast<const uint8_t *>(data);
      bytes.insert(bytes.end(), p, p + size);
      return *this;
    }

    Bytes finish() {
      auto size = static_cast<uint32_t>(bytes.size() - sizeof(uint32_t));
      std::memcpy(bytes.data(), &size, sizeof(size));
      return std::move(bytes);
    }

  private:
    Bytes bytes;
  };

  class Reader {
  public:
    Reader(const uint8_t *data, size_t size):
        p(data),
        left(size) {
    }

    template<class T>
    T get() {
      T value {};
      if (left < sizeof(T)) {
        ok = false;
        left = 0;
        return value;
      }
      std::memcpy(&value, p, sizeof(T));
      p += sizeof(T);
      left -= sizeof(T);
      return value;
    }

    std::wstring get_string(size_t chars) {
      if (left / sizeof(wchar_t) < chars) {
        ok = false;
        left = 0;
        return {};
      }
      std::wstring value(chars, L'\0');
      std::memcpy(&value[0], p, chars * sizeof(wchar_t));
      p += chars * sizeof(wchar_t);
      left -= chars * sizeof(wchar_t);
      return value;
    }

    const uint8_t *p;
    size_t left;
    bool ok = true;
  };

  struct FileEntry {
    std::wstring path;  ///< Full path on the owner's side, or a cleaned relative name on the receiver's side
    std::wstring name;
    uint64_t size = 0;
    uint64_t modified = 0;
    bool directory = false;
  };

  /// Makes a received name safe: only a relative path below the folder that is pasted into.
  inline bool clean_name(std::wstring &name) {
    std::wstring out;
    size_t start = 0;
    while (start <= name.size()) {
      auto end = std::min(name.find(L'\\', start), name.size());
      auto part = name.substr(start, end - start);
      for (auto &c : part) {
        if (c < 32 || std::wcschr(L"<>:\"/|?*", c)) {
          c = L'_';
        }
      }
      // Windows drops trailing dots and spaces, which could turn a harmless name into ".."
      while (!part.empty() && (part.back() == L'.' || part.back() == L' ')) {
        part.pop_back();
      }
      if (part.empty()) {
        return false;
      }
      auto base = part.substr(0, part.find(L'.'));
      while (!base.empty() && base.back() == L' ') {
        base.pop_back();
      }
      std::transform(base.begin(), base.end(), base.begin(), towupper);
      bool device = base == L"CON" || base == L"PRN" || base == L"AUX" || base == L"NUL" || base == L"CONIN$" || base == L"CONOUT$" ||
                    (base.size() == 4 && (base.rfind(L"COM", 0) == 0 || base.rfind(L"LPT", 0) == 0) && !iswalpha(base[3]));
      out += (out.empty() ? L"" : L"\\") + std::wstring(device ? L"_" : L"") + part;
      start = end + 1;
    }
    name = out;
    return !name.empty() && name.size() < MAX_PATH;
  }

  inline UINT format_id(int kind) {
    static const UINT ids[] = {
      CF_UNICODETEXT,
      RegisterClipboardFormatW(L"HTML Format"),
      RegisterClipboardFormatW(L"Rich Text Format"),
      CF_DIB,
      RegisterClipboardFormatW(L"PNG"),
      CF_HDROP,
    };
    return ids[kind];
  }

  /// Marks clipboard contents that came from the other PC, so they are never offered back.
  inline UINT marker_format() {
    static const UINT id = RegisterClipboardFormatW(L"LanRemoteClipboard");
    return id;
  }

  struct Callbacks {
    std::function<void(Bytes)> send;  ///< Sends bytes to the other end. Called from several threads.
    std::function<bool()> may_send;  ///< Whether contents may leave this PC now. Empty means always.
  };

  class Engine {
  public:
    /**
     * @param callbacks How to reach the other end.
     * @param focused Whether to announce copies right away. Moonlight waits until its window is in use.
     */
    Engine(Callbacks callbacks, bool focused):
        cb(std::move(callbacks)),
        focused(focused),
        announce_first(focused == false) {
      ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      ui = std::thread([this] {
        run_ui();
      });
      WaitForSingleObject(ready, INFINITE);
      server = std::thread([this] {
        run_server();
      });
    }

    ~Engine() {
      {
        std::lock_guard<std::mutex> lock(mutex);
        stopping = true;
      }
      changed.notify_all();
      PostMessageW(window, WM_CLOSE, 0, 0);
      ui.join();
      server.join();
      CloseHandle(ready);
    }

    Engine(const Engine &) = delete;
    Engine &operator=(const Engine &) = delete;

    /// Handles bytes from the other end. Returns false if they make no sense and the connection should end.
    bool receive(const uint8_t *data, size_t size) {
      input.insert(input.end(), data, data + size);
      size_t used = 0;
      while (input.size() - used >= sizeof(uint32_t)) {
        uint32_t length;
        std::memcpy(&length, input.data() + used, sizeof(length));
        if (length == 0 || length > max_frame) {
          return false;
        }
        if (input.size() - used - sizeof(length) < length) {
          break;
        }
        if (!handle(input.data() + used + sizeof(length), length)) {
          return false;
        }
        used += sizeof(length) + length;
      }
      input.erase(input.begin(), input.begin() + static_cast<ptrdiff_t>(used));
      return true;
    }

    /// Moonlight: the stream window gained or lost focus. Copies are announced only while it has focus.
    void set_focused(bool value) {
      focused = value;
      if (value) {
        PostMessageW(window, WM_APP_CHECK, 0, 0);
      }
    }

    /// Moonlight: files were dropped on the stream window. Drops them where the other PC's pointer is.
    void drop(std::vector<std::wstring> paths) {
      cb.send(Writer(Message::Drop).put(remember_dragged(std::move(paths))).finish());
    }

    /// Moonlight: the pointer left the stream window with the button held. If files are being dragged there, the drag continues here.
    void drag_out() {
      drag_out_asked = GetTickCount64();
      cb.send(Writer(Message::DragOut).finish());
    }

  private:
    static constexpr UINT WM_APP_CHECK = WM_APP + 1;
    static constexpr UINT WM_APP_OFFER = WM_APP + 2;
    static constexpr UINT WM_APP_DROP = WM_APP + 3;
    static constexpr UINT WM_APP_DRAG_OUT = WM_APP + 4;
    static constexpr UINT WM_APP_DRAG_OFFER = WM_APP + 5;
    static constexpr UINT_PTR drop_timer = 1;
    static constexpr UINT_PTR give_up_timer = 2;
    static constexpr ULONG_PTR own_input = 0x4C52434C;  ///< Tells our own button presses from the person's

    struct Snapshot {
      std::vector<FileEntry> files;
      std::vector<std::wstring> dragged;  ///< Set for files that were dragged, which don't need a paste to be released
    };

    struct Reply {
      bool done = false;
      bool ok = false;
      Bytes data;
    };

    // ---- Asking the other end ----

    /// Asks for something and waits. Must not be called from the thread that calls receive().
    bool request(Message type, const std::function<void(Writer &)> &fill, Bytes &out, std::chrono::seconds timeout) {
      std::unique_lock<std::mutex> lock(mutex);
      if (stopping) {
        return false;
      }
      auto id = ++last_request;
      auto reply = std::make_shared<Reply>();
      waiting[id] = reply;
      lock.unlock();

      Writer writer(type);
      writer.put(id);
      fill(writer);
      cb.send(writer.finish());

      lock.lock();
      changed.wait_for(lock, timeout, [&] {
        return reply->done || stopping;
      });
      waiting.erase(id);
      if (!reply->ok) {
        return false;
      }
      out = std::move(reply->data);
      return true;
    }

    bool handle(const uint8_t *data, size_t size) {
      Reader in(data, size);
      auto type = static_cast<Message>(in.get<uint8_t>());
      switch (type) {
        case Message::Offer:
          {
            auto id = in.get<uint32_t>();
            auto kinds = in.get<uint32_t>();
            if (in.ok) {
              PostMessageW(window, WM_APP_OFFER, id, kinds);
            }
            return in.ok;
          }
        case Message::Drop:
          {
            auto id = in.get<uint32_t>();
            if (in.ok) {
              PostMessageW(window, WM_APP_DROP, id, 0);
            }
            return in.ok;
          }
        case Message::DragOut:
          PostMessageW(window, WM_APP_DRAG_OUT, 0, 0);
          return true;
        case Message::DragOffer:
          {
            auto id = in.get<uint32_t>();
            if (in.ok) {
              PostMessageW(window, WM_APP_DRAG_OFFER, id, 0);
            }
            return in.ok;
          }
        case Message::Data:
          {
            auto id = in.get<uint32_t>();
            auto ok = in.get<uint8_t>();
            if (in.ok) {
              std::lock_guard<std::mutex> lock(mutex);
              auto it = waiting.find(id);
              if (it != waiting.end()) {
                it->second->done = true;
                it->second->ok = ok != 0;
                it->second->data.assign(in.p, in.p + in.left);
                changed.notify_all();
              }
            }
            return in.ok;
          }
        case Message::Get:
        case Message::GetFile:
          {
            std::lock_guard<std::mutex> lock(mutex);
            if (jobs.size() > 1000) {
              return false;
            }
            jobs.emplace_back(data, data + size);
            changed.notify_all();
            return true;
          }
      }
      return false;
    }

    // ---- Answering the other end ----

    void run_server() {
      std::unique_lock<std::mutex> lock(mutex);
      while (true) {
        changed.wait(lock, [this] {
          return stopping || !jobs.empty();
        });
        if (stopping) {
          return;
        }
        auto job = std::move(jobs.front());
        jobs.pop_front();
        lock.unlock();
        answer(job);
        lock.lock();
      }
    }

    void answer(const Bytes &job) {
      Reader in(job.data(), job.size());
      auto type = static_cast<Message>(in.get<uint8_t>());
      auto request_id = in.get<uint32_t>();
      auto offer = in.get<uint32_t>();
      Bytes out;
      bool ok = false;
      if (type == Message::Get) {
        auto kind = in.get<uint8_t>();
        ok = in.ok && kind < KindCount && read_own(offer, kind, out);
      } else {
        auto index = in.get<uint32_t>();
        auto offset = in.get<uint64_t>();
        auto length = in.get<uint32_t>();
        ok = in.ok && length <= file_chunk && read_own_file(offer, index, offset, length, out);
      }
      if (!ok || out.size() > max_frame - 16) {
        ok = false;
        out.clear();
      }
      cb.send(Writer(Message::Data).put(request_id).put<uint8_t>(ok).put(out.data(), out.size()).finish());
    }

    bool read_own(uint32_t offer, uint8_t kind, Bytes &out) {
      std::vector<std::wstring> paths;
      {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = snapshots.find(offer);
        if (it != snapshots.end()) {
          paths = it->second.dragged;
        }
      }
      if (!paths.empty()) {
        return kind == Files && share_files(offer, paths, out);
      }

      if (cb.may_send && !cb.may_send()) {
        return false;
      }
      if (!open_clipboard(nullptr)) {
        return false;
      }
      bool ok = false;
      // Only what was announced: anything copied since then has its own offer
      if (offer == offered_id && GetClipboardSequenceNumber() == offered_sequence) {
        if (auto handle = GetClipboardData(format_id(kind))) {
          if (kind == Files) {
            paths = dropped_paths(static_cast<HDROP>(handle));
            ok = !paths.empty();
          } else if (auto data = static_cast<const uint8_t *>(GlobalLock(handle))) {
            out.assign(data, data + GlobalSize(handle));
            GlobalUnlock(handle);
            ok = !out.empty();
          }
        }
        // Reading can make the program that copied fill in its data, which counts as a change. It's still the same copy.
        offered_sequence = GetClipboardSequenceNumber();
      }
      CloseClipboard();
      if (!ok || kind != Files) {
        return ok;
      }

      return share_files(offer, paths, out);
    }

    static std::vector<std::wstring> dropped_paths(HDROP drop) {
      std::vector<std::wstring> paths;
      auto count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
      for (UINT i = 0; i < count; i++) {
        std::wstring path(DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0');
        path.resize(DragQueryFileW(drop, i, &path[0], static_cast<UINT>(path.size())));
        paths.push_back(path);
      }
      return paths;
    }

    /// Lists the files for the other end, and from then on lets it read them.
    bool share_files(uint32_t offer, const std::vector<std::wstring> &paths, Bytes &out) {
      std::vector<FileEntry> files;
      if (!list_files(paths, files)) {
        return false;
      }
      pack_files(files, out);
      std::lock_guard<std::mutex> lock(mutex);
      snapshots[offer].files = std::move(files);
      trim_snapshots();
      return true;
    }

    uint32_t remember_dragged(std::vector<std::wstring> paths) {
      auto id = ++last_offer;
      std::lock_guard<std::mutex> lock(mutex);
      snapshots[id].dragged = std::move(paths);
      trim_snapshots();
      return id;
    }

    /// Older lists stay for a while, because a big copy can outlast the next one. The caller holds the mutex.
    void trim_snapshots() {
      while (snapshots.size() > 8) {
        snapshots.erase(snapshots.begin());
      }
    }

    static bool list_files(const std::vector<std::wstring> &paths, std::vector<FileEntry> &out) {
      for (auto path : paths) {
        while (path.size() > 3 && path.back() == L'\\') {
          path.pop_back();
        }
        auto name = path.substr(path.find_last_of(L'\\') + 1);
        if (name.empty()) {
          // A whole drive, such as "D:\"
          name = L"Drive " + path.substr(0, 1);
        }
        if (!list_one(path, name, out)) {
          return false;
        }
      }
      return !out.empty();
    }

    static std::wstring long_path(const std::wstring &path) {
      if (path.rfind(L"\\\\?\\", 0) == 0) {
        return path;
      }
      return path.rfind(L"\\\\", 0) == 0 ? L"\\\\?\\UNC" + path.substr(1) : L"\\\\?\\" + path;
    }

    static bool list_one(const std::wstring &path, const std::wstring &name, std::vector<FileEntry> &out) {
      WIN32_FILE_ATTRIBUTE_DATA info {};
      // Failing the whole paste is better than leaving something out without saying so
      if (out.size() >= max_files || name.size() >= MAX_PATH || !GetFileAttributesExW(long_path(path).c_str(), GetFileExInfoStandard, &info)) {
        return false;
      }
      FileEntry entry;
      entry.path = path;
      entry.name = name;
      entry.directory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
      entry.size = entry.directory ? 0 : (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
      entry.modified = (static_cast<uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) | info.ftLastWriteTime.dwLowDateTime;
      out.push_back(entry);
      // Links to other folders are not followed: they can form a loop
      if (!entry.directory || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        return true;
      }

      WIN32_FIND_DATAW found;
      auto search = FindFirstFileW((long_path(path) + (path.back() == L'\\' ? L"*" : L"\\*")).c_str(), &found);
      if (search == INVALID_HANDLE_VALUE) {
        return false;
      }
      bool ok = true;
      do {
        std::wstring child = found.cFileName;
        if (child != L"." && child != L"..") {
          ok = list_one(path + (path.back() == L'\\' ? L"" : L"\\") + child, name + L"\\" + child, out);
        }
      } while (ok && FindNextFileW(search, &found));
      ok = ok && GetLastError() == ERROR_NO_MORE_FILES;
      FindClose(search);
      return ok;
    }

    static void pack_files(const std::vector<FileEntry> &files, Bytes &out) {
      Writer writer(Message::Data);
      for (auto &file : files) {
        writer.put<uint8_t>(file.directory).put(file.size).put(file.modified);
        writer.put(static_cast<uint16_t>(file.name.size())).put(file.name.data(), file.name.size() * sizeof(wchar_t));
      }
      auto bytes = writer.finish();
      out.assign(bytes.begin() + 5, bytes.end());
    }

    bool read_own_file(uint32_t offer, uint32_t index, uint64_t offset, uint32_t length, Bytes &out) {
      std::wstring path;
      {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = snapshots.find(offer);
        if (it == snapshots.end() || index >= it->second.files.size() || it->second.files[index].directory) {
          return false;
        }
        path = it->second.files[index].path;
      }
      auto file = CreateFileW(long_path(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
      if (file == INVALID_HANDLE_VALUE) {
        return false;
      }
      out.resize(length);
      OVERLAPPED at {};
      at.Offset = static_cast<DWORD>(offset);
      at.OffsetHigh = static_cast<DWORD>(offset >> 32);
      DWORD got = 0;
      bool ok = ReadFile(file, out.data(), length, &got, &at) || GetLastError() == ERROR_HANDLE_EOF;
      CloseHandle(file);
      out.resize(got);
      return ok;
    }

    // ---- This PC's clipboard ----

    static bool open_clipboard(HWND owner) {
      for (int i = 0; i < 50; i++) {
        if (OpenClipboard(owner)) {
          return true;
        }
        Sleep(10);
      }
      return false;
    }

    /// Tells the other end what kinds of data were copied here. Never reads the data.
    void announce() {
      auto sequence = GetClipboardSequenceNumber();
      if (!focused || sequence == offered_sequence || IsClipboardFormatAvailable(marker_format())) {
        return;
      }
      uint32_t kinds = 0;
      for (int kind = 0; kind < KindCount; kind++) {
        if (IsClipboardFormatAvailable(format_id(kind))) {
          kinds |= 1u << kind;
        }
      }
      if (kinds & (1u << Files)) {
        kinds = 1u << Files;
      }
      auto id = ++last_offer;
      offered_id = id;
      offered_sequence = sequence;
      cb.send(Writer(Message::Offer).put(id).put(kinds).finish());
    }

    void accept_offer(uint32_t id, uint32_t kinds) {
      if (kinds == 0) {
        if (current && OleIsCurrentClipboard(current) == S_OK) {
          OleSetClipboard(nullptr);
        }
        release_current();
        return;
      }
      auto object = new DataObject(*this, id, kinds);
      HRESULT result = E_FAIL;
      for (int i = 0; i < 50 && FAILED(result = OleSetClipboard(object)); i++) {
        Sleep(10);
      }
      release_current();
      if (SUCCEEDED(result)) {
        current = object;
      } else {
        object->Release();
      }
    }

    void release_current() {
      if (current) {
        current->Release();
        current = nullptr;
      }
    }

    // ---- Dragging ----

    static bool button_down() {
      return GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON) < 0;
    }

    static void press(bool down) {
      INPUT input {};
      input.type = INPUT_MOUSE;
      bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;
      input.mi.dwFlags = down ? (swapped ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_LEFTDOWN) : (swapped ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_LEFTUP);
      input.mi.dwExtraInfo = own_input;
      SendInput(1, &input, sizeof(input));
    }

    static void nudge(int by) {
      INPUT input {};
      input.type = INPUT_MOUSE;
      input.mi.dwFlags = MOUSEEVENTF_MOVE;
      input.mi.dx = by;
      input.mi.dwExtraInfo = own_input;
      SendInput(1, &input, sizeof(input));
    }

    /// An invisible window under the pointer, so that it gets the next press or drop.
    HWND window_at_pointer(int size) {
      POINT at;
      GetCursorPos(&at);
      auto w = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE, class_name(), L"", WS_POPUP, at.x - size / 2, at.y - size / 2, size, size, nullptr, nullptr, GetModuleHandleW(nullptr), this);
      if (w) {
        SetLayeredWindowAttributes(w, 0, 1, LWA_ALPHA);
        SetWindowPos(w, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
      }
      return w;
    }

    /**
     * Starts a real drag on this PC. Windows only allows that from a button press, so press the button on a window of our own.
     * @param held The person is holding the button now, and letting go ends the drag. Otherwise it ends by itself.
     */
    void start_drag(uint32_t id, bool held) {
      if (drag_window || button_down() != held) {
        return;
      }
      drag_offer = id;
      drag_held = held;
      let_go = false;
      if (held) {
        // Our own release and press hide the person's from Windows' button state, so watch for theirs directly
        hooked() = this;
        hook = SetWindowsHookExW(WH_MOUSE_LL, mouse_hook, GetModuleHandleW(nullptr), 0);
        press(false);
        pump(60);
      }
      drag_window = window_at_pointer(32);
      if (!drag_window) {
        end_drag();
        return;
      }
      SetTimer(drag_window, give_up_timer, 2000, nullptr);
      press(true);
    }

    static void pump(DWORD milliseconds) {
      auto end = GetTickCount64() + milliseconds;
      for (auto now = GetTickCount64(); now < end; now = GetTickCount64()) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(end - now), QS_SENDMESSAGE);
        MSG message;
        PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);  // Runs the hook without taking other messages
      }
    }

    static Engine *&hooked() {
      static Engine *engine = nullptr;
      return engine;
    }

    static LRESULT CALLBACK mouse_hook(int code, WPARAM message, LPARAM lparam) {
      auto info = reinterpret_cast<MSLLHOOKSTRUCT *>(lparam);
      if (code == HC_ACTION && (message == WM_LBUTTONUP || message == WM_RBUTTONUP) && info->dwExtraInfo != own_input && hooked()) {
        hooked()->let_go = true;
      }
      return CallNextHookEx(nullptr, code, message, lparam);
    }

    void drag_started() {
      KillTimer(drag_window, give_up_timer);
      ReleaseCapture();
      ShowWindow(drag_window, SW_HIDE);
      auto object = new DataObject(*this, drag_offer, 1u << Files);
      auto source = new DropSource(*this);
      // Windows looks at the drag again only when the pointer moves
      std::atomic<bool> done {false};
      std::thread mover([&] {
        for (int by = 1; !done; by = -by) {
          nudge(by);
          Sleep(50);
        }
      });
      DWORD effect = 0;
      DoDragDrop(object, source, DROPEFFECT_COPY, &effect);
      done = true;
      mover.join();
      source->Release();
      object->Release();
      end_drag();
    }

    void end_drag() {
      if (hook) {
        UnhookWindowsHookEx(hook);
        hook = nullptr;
        hooked() = nullptr;
      }
      if (button_down() && (!drag_held || let_go)) {
        press(false);
      }
      if (drag_window) {
        auto w = drag_window;
        drag_window = nullptr;
        DestroyWindow(w);
      }
    }

    /// The other PC's pointer left the stream while its button is down. If a file drag is going on here, read what it holds.
    void catch_drag() {
      if (catcher) {
        return;
      }
      GUITHREADINFO info {};
      info.cbSize = sizeof(info);
      wchar_t name[64] = L"";
      if (button_down() && GetGUIThreadInfo(0, &info) && info.hwndCapture) {
        GetClassNameW(info.hwndCapture, name, 64);
      }
      // The window that Windows itself uses to follow every drag and drop. Anything else is a selection, a scroll bar and so on.
      if (std::wcscmp(name, L"CLIPBRDWNDCLASS") != 0) {
        cb.send(Writer(Message::DragOffer).put<uint32_t>(0).finish());
        return;
      }
      catcher = window_at_pointer(200);
      if (!catcher) {
        return;
      }
      auto target = new CatchTarget(*this);
      RegisterDragDrop(catcher, target);
      target->Release();
      catch_started = GetTickCount64();
      SetTimer(catcher, give_up_timer, 50, nullptr);
      nudge(1);
      nudge(-1);
    }

    void caught(IDataObject *data) {
      if (caught_once) {
        return;
      }
      caught_once = true;
      std::vector<std::wstring> paths;
      FORMATETC format {CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
      STGMEDIUM medium {};
      if (data->GetData(&format, &medium) == S_OK) {
        paths = dropped_paths(static_cast<HDROP>(medium.hGlobal));
        ReleaseStgMedium(&medium);
      }
      cb.send(Writer(Message::DragOffer).put(paths.empty() ? 0 : remember_dragged(std::move(paths))).finish());
    }

    /// Stays under the pointer until the button is up, so that the drag here ends without dropping anything.
    void end_catch() {
      if (catcher) {
        auto w = catcher;
        catcher = nullptr;
        caught_once = false;
        RevokeDragDrop(w);
        DestroyWindow(w);
      }
    }

    static const wchar_t *class_name() {
      return L"LanRemoteClipboard";
    }

    static LRESULT CALLBACK window_proc(HWND w, UINT message, WPARAM wparam, LPARAM lparam) {
      if (message == WM_NCCREATE) {
        SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW *>(lparam)->lpCreateParams));
      }
      auto self = reinterpret_cast<Engine *>(GetWindowLongPtrW(w, GWLP_USERDATA));
      if (self && w == self->window) {
        switch (message) {
          case WM_CLIPBOARDUPDATE:
          case WM_APP_CHECK:
            self->announce();
            return 0;
          case WM_APP_OFFER:
            self->accept_offer(static_cast<uint32_t>(wparam), static_cast<uint32_t>(lparam));
            return 0;
          case WM_APP_DROP:
            // The pointer's new position travels separately and may still be on its way
            self->drag_offer = static_cast<uint32_t>(wparam);
            SetTimer(w, drop_timer, 150, nullptr);
            return 0;
          case WM_TIMER:
            KillTimer(w, wparam);
            if (wparam == drop_timer) {
              self->start_drag(self->drag_offer, false);
            }
            return 0;
          case WM_APP_DRAG_OUT:
            self->catch_drag();
            return 0;
          case WM_APP_DRAG_OFFER:
            // Only as the answer to a drag that this side reported, never on the other end's initiative
            if (self->drag_out_asked && GetTickCount64() - self->drag_out_asked < 3000 && wparam) {
              self->start_drag(static_cast<uint32_t>(wparam), true);
            }
            self->drag_out_asked = 0;
            return 0;
          case WM_CLOSE:
            PostQuitMessage(0);
            return 0;
        }
      } else if (self && w == self->drag_window) {
        switch (message) {
          case WM_LBUTTONDOWN:
            self->drag_started();
            return 0;
          case WM_TIMER:
            // The press went somewhere else
            press(false);
            self->end_drag();
            return 0;
        }
      } else if (self && w == self->catcher && message == WM_TIMER) {
        if (!button_down() || GetTickCount64() - self->catch_started > 3000) {
          if (!self->caught_once) {
            self->cb.send(Writer(Message::DragOffer).put<uint32_t>(0).finish());
          }
          self->end_catch();
        }
        return 0;
      }
      return DefWindowProcW(w, message, wparam, lparam);
    }

    void run_ui() {
      OleInitialize(nullptr);
      WNDCLASSW cls {};
      cls.lpfnWndProc = window_proc;
      cls.hInstance = GetModuleHandleW(nullptr);
      cls.lpszClassName = class_name();
      RegisterClassW(&cls);
      window = CreateWindowExW(0, class_name(), L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, cls.hInstance, this);
      // The controlled PC's clipboard from before the connection stays where it is; the person's own is offered
      offered_sequence = announce_first ? 0 : GetClipboardSequenceNumber();
      AddClipboardFormatListener(window);
      SetEvent(ready);

      MSG message;
      while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
      }

      // The contents can't be fetched any more, so don't leave empty placeholders behind
      if (current && OleIsCurrentClipboard(current) == S_OK) {
        OleSetClipboard(nullptr);
      }
      release_current();
      RemoveClipboardFormatListener(window);
      DestroyWindow(window);
      OleUninitialize();
    }

    // ---- What other programs on this PC see ----

    template<class Interface>
    class ComObject: public Interface {
    public:
      ULONG STDMETHODCALLTYPE AddRef() override {
        return ++references;
      }

      ULONG STDMETHODCALLTYPE Release() override {
        auto left = --references;
        if (left == 0) {
          delete this;
        }
        return left;
      }

      virtual ~ComObject() = default;

    private:
      std::atomic<ULONG> references {1};
    };

    /// One file, read from the other PC piece by piece.
    class FileStream: public ComObject<IStream> {
    public:
      FileStream(Engine &engine, uint32_t offer, uint32_t index, uint64_t size):
          engine(engine),
          offer(offer),
          index(index),
          size(size) {
      }

      HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
        if (id == IID_IUnknown || id == IID_IStream || id == IID_ISequentialStream) {
          *out = static_cast<IStream *>(this);
          this->AddRef();
          return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
      }

      HRESULT STDMETHODCALLTYPE Read(void *out, ULONG wanted, ULONG *got) override {
        ULONG done = 0;
        auto target = static_cast<uint8_t *>(out);
        HRESULT result = S_OK;
        while (done < wanted && position < size) {
          if (position < buffer_start || position >= buffer_start + buffer.size()) {
            auto length = static_cast<uint32_t>(std::min<uint64_t>(file_chunk, size - position));
            auto start = position;
            bool ok = engine.request(Message::GetFile, [&](Writer &w) {
              w.put(offer).put(index).put(start).put(length);
            },
                                     buffer, std::chrono::seconds(30));
            // Coming up short means the file changed or the connection dropped. Never pass that off as a complete file.
            if (!ok || buffer.size() != length) {
              buffer.clear();
              result = STG_E_READFAULT;
              break;
            }
            buffer_start = position;
          }
          auto from = static_cast<size_t>(position - buffer_start);
          auto count = static_cast<ULONG>(std::min<size_t>(wanted - done, buffer.size() - from));
          std::memcpy(target + done, buffer.data() + from, count);
          done += count;
          position += count;
        }
        if (got) {
          *got = done;
        }
        return FAILED(result) ? result : done < wanted ? S_FALSE : S_OK;
      }

      HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER *now) override {
        int64_t base = origin == STREAM_SEEK_SET ? 0 : static_cast<int64_t>(origin == STREAM_SEEK_CUR ? position : size);
        if (origin > STREAM_SEEK_END || base + move.QuadPart < 0) {
          return STG_E_INVALIDFUNCTION;
        }
        position = static_cast<uint64_t>(base + move.QuadPart);
        if (now) {
          now->QuadPart = position;
        }
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE CopyTo(IStream *target, ULARGE_INTEGER wanted, ULARGE_INTEGER *read, ULARGE_INTEGER *written) override {
        Bytes chunk(256 * 1024);
        uint64_t total = 0;
        HRESULT result = S_OK;
        while (total < wanted.QuadPart) {
          ULONG got = 0;
          ULONG put = 0;
          result = Read(chunk.data(), static_cast<ULONG>(std::min<uint64_t>(chunk.size(), wanted.QuadPart - total)), &got);
          if (FAILED(result) || got == 0) {
            break;
          }
          result = target->Write(chunk.data(), got, &put);
          total += put;
          if (FAILED(result) || put != got) {
            break;
          }
        }
        if (read) {
          read->QuadPart = total;
        }
        if (written) {
          written->QuadPart = total;
        }
        return FAILED(result) ? result : S_OK;
      }

      HRESULT STDMETHODCALLTYPE Stat(STATSTG *out, DWORD) override {
        std::memset(out, 0, sizeof(*out));
        out->type = STGTY_STREAM;
        out->cbSize.QuadPart = size;
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE Write(const void *, ULONG, ULONG *) override {
        return STG_E_ACCESSDENIED;
      }

      HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override {
        return STG_E_ACCESSDENIED;
      }

      HRESULT STDMETHODCALLTYPE Commit(DWORD) override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE Revert() override {
        return E_NOTIMPL;
      }

      HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
        return STG_E_INVALIDFUNCTION;
      }

      HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
        return STG_E_INVALIDFUNCTION;
      }

      HRESULT STDMETHODCALLTYPE Clone(IStream **) override {
        return E_NOTIMPL;
      }

    private:
      Engine &engine;
      uint32_t offer;
      uint32_t index;
      uint64_t size;
      uint64_t position = 0;
      uint64_t buffer_start = 0;
      Bytes buffer;
    };

    /// Stands in for the other PC's clipboard. Asks for contents only when a program reads them.
    class DataObject: public ComObject<IDataObject>, public IDataObjectAsyncCapability {
    public:
      DataObject(Engine &engine, uint32_t offer, uint32_t kinds):
          engine(engine),
          offer(offer),
          kinds(kinds) {
        for (int kind = 0; kind < Files; kind++) {
          if (kinds & (1u << kind)) {
            add(format_id(kind), TYMED_HGLOBAL);
          }
        }
        if (kinds & (1u << Files)) {
          add(descriptor_format(), TYMED_HGLOBAL);
          add(contents_format(), TYMED_ISTREAM);
          add(effect_format(), TYMED_HGLOBAL);
        }
        add(marker_format(), TYMED_HGLOBAL);
        // Keeps Windows' clipboard history, its cloud sync and well-behaved clipboard managers from reading it
        add(exclude_format(), TYMED_HGLOBAL);
        add(history_format(), TYMED_HGLOBAL);
        add(cloud_format(), TYMED_HGLOBAL);
      }

      ULONG STDMETHODCALLTYPE AddRef() override {
        return ComObject<IDataObject>::AddRef();
      }

      ULONG STDMETHODCALLTYPE Release() override {
        return ComObject<IDataObject>::Release();
      }

      HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
        if (id == IID_IUnknown || id == IID_IDataObject) {
          *out = static_cast<IDataObject *>(this);
        } else if (id == __uuidof(IDataObjectAsyncCapability) && (kinds & (1u << Files))) {
          *out = static_cast<IDataObjectAsyncCapability *>(this);
        } else {
          *out = nullptr;
          return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE GetData(FORMATETC *wanted, STGMEDIUM *out) override {
        std::memset(out, 0, sizeof(*out));
        auto supported = QueryGetData(wanted);
        if (supported != S_OK) {
          return supported;
        }
        auto format = wanted->cfFormat;
        if (format == contents_format()) {
          if (!load_files() || wanted->lindex < 0 || static_cast<size_t>(wanted->lindex) >= files.size()) {
            return DV_E_LINDEX;
          }
          auto index = static_cast<uint32_t>(wanted->lindex);
          out->tymed = TYMED_ISTREAM;
          out->pstm = new FileStream(engine, offer, index, files[index].size);
          return S_OK;
        }
        if (format == descriptor_format()) {
          return load_files() ? describe_files(out) : E_FAIL;
        }
        if (format == effect_format()) {
          DWORD copy = DROPEFFECT_COPY;
          return give(out, &copy, sizeof(copy));
        }
        if (format == marker_format() || format == exclude_format() || format == history_format() || format == cloud_format()) {
          DWORD zero = 0;
          return give(out, &zero, sizeof(zero));
        }
        for (uint8_t kind = 0; kind < Files; kind++) {
          if (format == format_id(kind)) {
            Bytes data;
            return fetch(kind, data, 20) && valid(kind, data) ? give(out, data.data(), data.size()) : E_FAIL;
          }
        }
        return DV_E_FORMATETC;
      }

      HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC *wanted) override {
        for (auto &format : formats) {
          if (format.cfFormat == wanted->cfFormat) {
            return !(format.tymed & wanted->tymed) ? DV_E_TYMED : wanted->dwAspect != DVASPECT_CONTENT ? DV_E_DVASPECT : S_OK;
          }
        }
        return DV_E_FORMATETC;
      }

      HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC **out) override {
        if (direction != DATADIR_GET) {
          *out = nullptr;
          return E_NOTIMPL;
        }
        return SHCreateStdEnumFmtEtc(static_cast<UINT>(formats.size()), formats.data(), out);
      }

      HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC *, STGMEDIUM *) override {
        return E_NOTIMPL;
      }

      HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC *, FORMATETC *out) override {
        out->ptd = nullptr;
        return DATA_S_SAMEFORMATETC;
      }

      HRESULT STDMETHODCALLTYPE SetData(FORMATETC *, STGMEDIUM *medium, BOOL release) override {
        // Explorer reports what it did with the files. Nothing here needs to know.
        if (release) {
          ReleaseStgMedium(medium);
        }
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC *, DWORD, IAdviseSink *, DWORD *) override {
        return OLE_E_ADVISENOTSUPPORTED;
      }

      HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override {
        return OLE_E_ADVISENOTSUPPORTED;
      }

      HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA **) override {
        return OLE_E_ADVISENOTSUPPORTED;
      }

      // Lets Explorer copy in the background and show its progress window

      HRESULT STDMETHODCALLTYPE SetAsyncMode(BOOL) override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE GetAsyncMode(BOOL *out) override {
        *out = TRUE;
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE StartOperation(IBindCtx *) override {
        busy = true;
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE InOperation(BOOL *out) override {
        *out = busy;
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE EndOperation(HRESULT, IBindCtx *, DWORD) override {
        busy = false;
        return S_OK;
      }

    private:
      static UINT descriptor_format() {
        static const UINT id = RegisterClipboardFormatW(L"FileGroupDescriptorW");
        return id;
      }

      static UINT contents_format() {
        static const UINT id = RegisterClipboardFormatW(L"FileContents");
        return id;
      }

      static UINT effect_format() {
        static const UINT id = RegisterClipboardFormatW(L"Preferred DropEffect");
        return id;
      }

      static UINT exclude_format() {
        static const UINT id = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
        return id;
      }

      static UINT history_format() {
        static const UINT id = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
        return id;
      }

      static UINT cloud_format() {
        static const UINT id = RegisterClipboardFormatW(L"CanUploadToCloudClipboard");
        return id;
      }

      void add(UINT format, DWORD tymed) {
        formats.push_back({static_cast<CLIPFORMAT>(format), nullptr, DVASPECT_CONTENT, -1, tymed});
      }

      static HRESULT give(STGMEDIUM *out, const void *data, size_t size) {
        auto memory = GlobalAlloc(GMEM_MOVEABLE, size);
        if (!memory) {
          return E_OUTOFMEMORY;
        }
        std::memcpy(GlobalLock(memory), data, size);
        GlobalUnlock(memory);
        out->tymed = TYMED_HGLOBAL;
        out->hGlobal = memory;
        return S_OK;
      }

      bool fetch(uint8_t kind, Bytes &data, int seconds) {
        return engine.request(Message::Get, [&](Writer &w) {
          w.put(offer).put(kind);
        },
                              data, std::chrono::seconds(seconds));
      }

      /// Programs trust these formats to be well formed, so check what they rely on.
      static bool valid(uint8_t kind, Bytes &data) {
        if (kind == Text) {
          data.resize(data.size() / 2 * 2);
          data.insert(data.end(), 2, 0);
        } else if (kind == Html || kind == Rtf) {
          data.push_back(0);
        } else if (kind == Image) {
          BITMAPINFOHEADER header;
          if (data.size() < sizeof(header)) {
            return false;
          }
          std::memcpy(&header, data.data(), sizeof(header));
          auto bits = header.biBitCount;
          if (header.biSize < sizeof(header) || header.biSize > sizeof(BITMAPV5HEADER) || header.biWidth <= 0 || header.biWidth > 65536 ||
              header.biHeight == 0 || header.biHeight > 65536 || header.biHeight < -65536 || header.biClrUsed > 256 ||
              (bits != 1 && bits != 4 && bits != 8 && bits != 16 && bits != 24 && bits != 32) ||
              (header.biCompression != BI_RGB && header.biCompression != BI_BITFIELDS)) {
            return false;
          }
          uint64_t palette = header.biClrUsed ? header.biClrUsed : bits <= 8 ? 1u << bits : 0;
          uint64_t masks = header.biCompression == BI_BITFIELDS && header.biSize == sizeof(header) ? 12 : 0;
          uint64_t row = (static_cast<uint64_t>(header.biWidth) * bits + 31) / 32 * 4;
          uint64_t rows = static_cast<uint64_t>(header.biHeight < 0 ? -static_cast<int64_t>(header.biHeight) : header.biHeight);
          return data.size() >= header.biSize + masks + palette * 4 + row * rows;
        }
        return true;
      }

      bool load_files() {
        if (!files.empty()) {
          return true;
        }
        Bytes data;
        if (!fetch(Files, data, 60)) {
          return false;
        }
        Reader in(data.data(), data.size());
        std::vector<FileEntry> list;
        while (in.left > 0) {
          FileEntry entry;
          entry.directory = in.get<uint8_t>() != 0;
          entry.size = in.get<uint64_t>();
          entry.modified = in.get<uint64_t>();
          entry.name = in.get_string(in.get<uint16_t>());
          if (!in.ok || list.size() >= max_files || !clean_name(entry.name)) {
            return false;
          }
          list.push_back(std::move(entry));
        }
        files = std::move(list);
        return !files.empty();
      }

      HRESULT describe_files(STGMEDIUM *out) const {
        Bytes data(sizeof(UINT) + files.size() * sizeof(FILEDESCRIPTORW));
        auto count = static_cast<UINT>(files.size());
        std::memcpy(data.data(), &count, sizeof(count));
        for (size_t i = 0; i < files.size(); i++) {
          FILEDESCRIPTORW item {};
          item.dwFlags = FD_ATTRIBUTES | FD_WRITESTIME | FD_PROGRESSUI | FD_UNICODE | (files[i].directory ? 0 : FD_FILESIZE);
          item.dwFileAttributes = files[i].directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
          item.ftLastWriteTime.dwLowDateTime = static_cast<DWORD>(files[i].modified);
          item.ftLastWriteTime.dwHighDateTime = static_cast<DWORD>(files[i].modified >> 32);
          item.nFileSizeLow = static_cast<DWORD>(files[i].size);
          item.nFileSizeHigh = static_cast<DWORD>(files[i].size >> 32);
          files[i].name.copy(item.cFileName, MAX_PATH - 1);
          std::memcpy(data.data() + sizeof(UINT) + i * sizeof(item), &item, sizeof(item));
        }
        return give(out, data.data(), data.size());
      }

      Engine &engine;
      uint32_t offer;
      uint32_t kinds;
      std::vector<FORMATETC> formats;
      std::vector<FileEntry> files;
      bool busy = false;
    };

    class DropSource: public ComObject<IDropSource> {
    public:
      explicit DropSource(Engine &engine):
          engine(engine) {
      }

      HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
        if (id == IID_IUnknown || id == IID_IDropSource) {
          *out = static_cast<IDropSource *>(this);
          this->AddRef();
          return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
      }

      HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape, DWORD keys) override {
        if (escape) {
          return DRAGDROP_S_CANCEL;
        }
        // Without a held button, wait a moment so that the window under the pointer can react
        bool over = engine.drag_held ? engine.let_go || !(keys & (MK_LBUTTON | MK_RBUTTON)) : GetTickCount64() - start > 400;
        return over ? DRAGDROP_S_DROP : S_OK;
      }

      HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override {
        return DRAGDROP_S_USEDEFAULTCURSORS;
      }

    private:
      Engine &engine;
      ULONGLONG start = GetTickCount64();
    };

    /// Receives a drag that is leaving this PC. Looks at what it holds, then refuses the drop.
    class CatchTarget: public ComObject<IDropTarget> {
    public:
      explicit CatchTarget(Engine &engine):
          engine(engine) {
      }

      HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
        if (id == IID_IUnknown || id == IID_IDropTarget) {
          *out = static_cast<IDropTarget *>(this);
          this->AddRef();
          return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
      }

      HRESULT STDMETHODCALLTYPE DragEnter(IDataObject *data, DWORD, POINTL, DWORD *effect) override {
        *effect = DROPEFFECT_NONE;
        engine.caught(data);
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD *effect) override {
        *effect = DROPEFFECT_NONE;
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE DragLeave() override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE Drop(IDataObject *, DWORD, POINTL, DWORD *effect) override {
        *effect = DROPEFFECT_NONE;
        return S_OK;
      }

    private:
      Engine &engine;
    };

    Callbacks cb;
    std::atomic<bool> focused;
    bool announce_first;
    HANDLE ready;
    std::thread ui;
    std::thread server;
    HWND window = nullptr;
    HWND drag_window = nullptr;
    uint32_t drag_offer = 0;
    bool drag_held = false;
    std::atomic<bool> let_go {false};
    HHOOK hook = nullptr;
    HWND catcher = nullptr;
    bool caught_once = false;
    ULONGLONG catch_started = 0;
    std::atomic<ULONGLONG> drag_out_asked {0};
    DataObject *current = nullptr;
    Bytes input;

    std::atomic<uint32_t> last_offer {0};
    std::atomic<uint32_t> offered_id {0};
    std::atomic<DWORD> offered_sequence {0};

    std::mutex mutex;  ///< Guards everything below
    std::condition_variable changed;
    bool stopping = false;
    uint32_t last_request = 0;
    std::map<uint32_t, std::shared_ptr<Reply>> waiting;
    std::deque<Bytes> jobs;
    std::map<uint32_t, Snapshot> snapshots;
  };
}  // namespace lan_clipboard
