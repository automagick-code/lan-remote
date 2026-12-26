// Stands in for lan-clipboard.exe in the connection test: passes everything on to the test program.
#include <windows.h>

static void copy(HANDLE from, HANDLE to) {
  char buffer[65536];
  DWORD got, put;
  while (ReadFile(from, buffer, sizeof(buffer), &got, nullptr) && got && WriteFile(to, buffer, got, &put, nullptr)) {
  }
  ExitProcess(0);
}

static DWORD WINAPI from_test(void *pipes) {
  auto p = static_cast<HANDLE *>(pipes);
  copy(p[1], GetStdHandle(STD_OUTPUT_HANDLE));
  return 0;
}

static HANDLE pipe_end(const wchar_t *name, DWORD access) {
  return CreateFileW(name, access, 0, nullptr, OPEN_EXISTING, 0, nullptr);
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
  HANDLE pipes[] = {pipe_end(L"\\\\.\\pipe\\clip-to-test", GENERIC_WRITE), pipe_end(L"\\\\.\\pipe\\clip-from-test", GENERIC_READ)};
  if (pipes[0] == INVALID_HANDLE_VALUE || pipes[1] == INVALID_HANDLE_VALUE) {
    return 1;
  }
  CreateThread(nullptr, 0, from_test, pipes, 0, nullptr);
  copy(GetStdHandle(STD_INPUT_HANDLE), pipes[0]);
}
