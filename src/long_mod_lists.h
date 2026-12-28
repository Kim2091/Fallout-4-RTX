#pragma once

// What a game with hundreds or thousands of plugins needs to start at all.
//
// 1. At its start the game looks for a settings file beside every active plugin (Data\<plugin>.ini) and asks for each of its 1500 or so
// settings on its own, whether that file is there or not. Next to no plugin has one. Under Wine a question about a file that is not there
// searches the whole Data folder: with 1900 plugins Skyrim's start stood still for minutes (2026-12-25), and both games ask this way. Here such a question gets the answer
// Windows gives, the default, without looking again. Files that are there are read as before, by whoever stood in the import table
// (another mod's reader included).
//
// 2. The game keeps every plugin open, and its C library allows 512 open files. Skyrim tried again for ever at the 508th plugin. The limit is
// raised to [Performance] MaxOpenFiles, unless another mod has raised it further.
namespace LongModLists {

void Install();
// One log line with what was answered, once the game has its data.
void Report();

} // namespace LongModLists
