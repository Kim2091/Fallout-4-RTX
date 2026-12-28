#pragma once

#include <windows.h>

#include <string>

// The readable crash log. On an unhandled exception,
// rtx-remix\logs\crash-<YYYY-MM-DD_HH-MM-SS>.txt is written ([SessionReport]
// CrashLog), then the exception goes on to whatever crash handler is
// registered (another crash logger, the game's own): the hook sits on
// UnhandledExceptionFilter itself, which runs the registered top-level filter
// afterwards, so no filter is replaced and none can displace this one. It
// holds, each part on its own so one that fails leaves the others:
//   - the plugins (.esm / .esp / .esl) whose forms were found in the
//     registers and on the stack, in the order they were found, and the
//     module that crashed;
//   - the exception: code and name, the module + offset it was raised at, the
//     address an access violation touched, the thread and its name;
//   - every register, annotated: module + offset, the class of the object it
//     points at (MSVC RTTI of the object's vtable), and for a game form its
//     form ID, form type, name and the plugins that define and last change it,
//     with a reference's base form and cell;
//   - the call stack (unwind data; function names where a PDB sits next to
//     the module);
//   - the top stack slots that hold an object, a form or a code address,
//     annotated the same way;
//   - the build, the game version, the player's last place, memory, the
//     engine's load order and every loaded module with its file version.
//
// The text is formatted into a buffer reserved at startup and written with
// WriteFile; every read of game memory is checked with VirtualQuery and runs
// under SEH. The work runs on a thread started at startup (its own stack, so a
// stack overflow can be described too) while the crashing thread waits for
// it, at most kWaitMs. The crashing thread writes it itself when that thread
// is gone.
namespace Report {
namespace CrashLog {

// Plugin load, after the config is read: reserves the buffers, starts the
// writer thread (which loads dbghelp.dll) and hooks UnhandledExceptionFilter.
void Start();

// Present: the thread that presents (the game's main thread), named in the log.
void NoteRenderThread();

// The engine's load order, "XX Name.esp" or "FE:XXX Name.esl" per line, for
// naming a form's plugin from its form ID when the form lists no file.
void SetLoadOrder(const std::string& lines);

// The player's place as last read, one line, for the log.
void NotePlace(const char* text);

// An unhandled exception reached the hook in this process.
bool Crashed();

// An MSVC C++ exception (0xE06D7363): the thrown type, the module that threw
// it and, for a std::exception, its what() text. Allocation free.
void DescribeCxxException(const EXCEPTION_RECORD* er, char* out, size_t out_n);

}  // namespace CrashLog
}  // namespace Report
