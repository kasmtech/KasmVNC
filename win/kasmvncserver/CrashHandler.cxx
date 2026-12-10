/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

// Crash reporting: on an unhandled exception, abort() or std::terminate,
// print a symbolised stack trace to stderr and write a minidump to
// %LOCALAPPDATA%\KasmVNC\crash-<pid>.dmp.

#include "CrashHandler.h"

#include <windows.h>
#include <dbghelp.h>

#include <csignal>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <exception>

namespace {
  volatile LONG inHandler = 0;

  void printFrame(HANDLE proc, DWORD64 addr)
  {
    alignas(SYMBOL_INFO) char symBuf[sizeof(SYMBOL_INFO) + 256];
    auto *sym = reinterpret_cast<SYMBOL_INFO *>(symBuf);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 symOffset = 0;

    IMAGEHLP_LINE64 line{};
    line.SizeOfStruct = sizeof(line);
    DWORD lineOffset = 0;

    char module[MAX_PATH] = "?";
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(addr), &mod)) {
      char path[MAX_PATH];
      if (GetModuleFileNameA(mod, path, sizeof(path))) {
        const char *base = strrchr(path, '\\');
        snprintf(module, sizeof(module), "%s", base ? base + 1 : path);
      }
    }

    if (SymFromAddr(proc, addr, &symOffset, sym)) {
      if (SymGetLineFromAddr64(proc, addr, &lineOffset, &line))
        fprintf(stderr, "  %016llx %s!%s+0x%llx (%s:%lu)\n", static_cast<unsigned long long>(addr), module,
                sym->Name, static_cast<unsigned long long>(symOffset), line.FileName, line.LineNumber);
      else
        fprintf(stderr, "  %016llx %s!%s+0x%llx\n", static_cast<unsigned long long>(addr), module, sym->Name,
                static_cast<unsigned long long>(symOffset));
    } else {
      fprintf(stderr, "  %016llx %s\n", static_cast<unsigned long long>(addr), module);
    }
  }

  void printStack(CONTEXT *ctx)
  {
    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(proc, nullptr, TRUE);

    if (ctx) {
      CONTEXT c = *ctx;
      STACKFRAME64 frame{};
      frame.AddrPC.Offset = c.Rip;
      frame.AddrPC.Mode = AddrModeFlat;
      frame.AddrFrame.Offset = c.Rbp;
      frame.AddrFrame.Mode = AddrModeFlat;
      frame.AddrStack.Offset = c.Rsp;
      frame.AddrStack.Mode = AddrModeFlat;
      for (int i = 0; i < 64; i++) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, GetCurrentThread(), &frame, &c, nullptr,
                         SymFunctionTableAccess64, SymGetModuleBase64, nullptr) ||
            !frame.AddrPC.Offset)
          break;
        printFrame(proc, frame.AddrPC.Offset);
      }
    } else {
      void *frames[64];
      const USHORT n = CaptureStackBackTrace(2, 64, frames, nullptr);
      for (USHORT i = 0; i < n; i++)
        printFrame(proc, reinterpret_cast<DWORD64>(frames[i]));
    }
    fflush(stderr);
  }

  void writeDump(EXCEPTION_POINTERS *ep)
  {
    // The server's data directory: main.cxx sets KASMVNC_DATA_DIR to the
    // per-user %LOCALAPPDATA%\KasmVNC, or for the service to
    // %ProgramData%\KasmVNC, which only SYSTEM and Administrators can read.
    char dir[MAX_PATH];
    char path[MAX_PATH];
    DWORD len = GetEnvironmentVariableA("KASMVNC_DATA_DIR", dir, sizeof(dir));
    if (len && len < sizeof(dir)) {
      snprintf(path, sizeof(path), "%s", dir);
    } else {
      len = GetEnvironmentVariableA("LOCALAPPDATA", dir, sizeof(dir));
      if (!len || len >= sizeof(dir))
        return;
      snprintf(path, sizeof(path), "%s\\KasmVNC", dir);
    }
    CreateDirectoryA(path, nullptr);
    snprintf(dir, sizeof(dir), "%s", path);
    snprintf(path, sizeof(path), "%s\\crash-%lu.dmp", dir, GetCurrentProcessId());

    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
      return;
    MINIDUMP_EXCEPTION_INFORMATION mei{GetCurrentThreadId(), ep, FALSE};
    if (MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f, MiniDumpWithIndirectlyReferencedMemory,
                          ep ? &mei : nullptr, nullptr, nullptr))
      fprintf(stderr, "Minidump written to %s\n", path);
    CloseHandle(f);
  }

  void report(const char *what, EXCEPTION_POINTERS *ep)
  {
    if (InterlockedExchange(&inHandler, 1))
      return;
    fprintf(stderr, "\n*** KasmVNC crashed: %s ***\n", what);
    printStack(ep ? ep->ContextRecord : nullptr);
    writeDump(ep);
    fflush(stderr);
  }

  LONG WINAPI unhandledFilter(EXCEPTION_POINTERS *ep)
  {
    char what[96];
    snprintf(what, sizeof(what), "exception 0x%08lx at %p",
             static_cast<unsigned long>(ep->ExceptionRecord->ExceptionCode), ep->ExceptionRecord->ExceptionAddress);
    report(what, ep);
    return EXCEPTION_EXECUTE_HANDLER;
  }

  void onAbort(int)
  {
    report("abort()", nullptr);
    _exit(3);
  }

  void onTerminate()
  {
    const char *what = "std::terminate";
    std::exception_ptr ex = std::current_exception();
    char buf[256];
    if (ex) {
      try {
        std::rethrow_exception(ex);
      } catch (const std::exception &e) {
        snprintf(buf, sizeof(buf), "uncaught exception: %s", e.what());
        what = buf;
      } catch (...) {
        what = "uncaught non-standard exception";
      }
    }
    report(what, nullptr);
    _exit(3);
  }
  void onInvalidParameter(const wchar_t *expr, const wchar_t *func, const wchar_t *file, unsigned line, uintptr_t)
  {
    char what[512];
    snprintf(what, sizeof(what), "invalid CRT parameter in %ls (%ls:%u): %ls", func ? func : L"?",
             file ? file : L"?", line, expr ? expr : L"?");
    report(what, nullptr);
    _exit(3);
  }

  void onPureCall()
  {
    report("pure virtual function call", nullptr);
    _exit(3);
  }
}

void kasmwin::installCrashHandler()
{
  _set_invalid_parameter_handler(onInvalidParameter);
  _set_purecall_handler(onPureCall);
  SetUnhandledExceptionFilter(unhandledFilter);
  signal(SIGABRT, onAbort);
  std::set_terminate(onTerminate);
  // Report assert() failures on stderr rather than in a dialog box.
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
  _set_error_mode(_OUT_TO_STDERR);
}
