# Third-party code

The libraries FO4RemixPlugin.dll and FO4RTX-Reporter.exe are built with keep
their own licences:

| Library | Where | Licence | Licence text | In which binary |
|---|---|---|---|---|
| miniz 3.1.2 (Rich Geldreich, RAD Game Tools, Valve Software), the release's `miniz.c` / `miniz.h` unchanged | `extern/miniz` | MIT; one part of `miniz.c` is also released into the public domain (Unlicense) | `extern/miniz/LICENSE`, and the end of `extern/miniz/miniz.c` | both |
| MinHook (Tsuda Kageyu), with the Hacker Disassembler Engine (Vyacheslav Patkov) | fetched at configure time (CMakeLists.txt, `FetchContent`) | BSD 2-Clause | `LICENSE.txt` in the fetched source | FO4RemixPlugin.dll |
| RTX Remix API header `remix_c.h` (NVIDIA) | `extern/remix` | MIT | header of the file | FO4RemixPlugin.dll |
| bcdec BC7 decoder (Sergii Kudlai) | `src/bcdec_bc7.h` | MIT or the Unlicense (dual) | header of the file | FO4RemixPlugin.dll |
| Tracy Profiler client (Bartosz Taudul), only with `-DFO4REMIX_ENABLE_TRACY=ON` | `extern/tracy` | BSD 3-Clause | not in `extern/tracy`; see the Tracy project | FO4RemixPlugin.dll built with Tracy only |
| F4SE SDK headers (ianpatt, behippo, purple) | `../f4se-0.7.7`, headers only | F4SE's own terms | with the SDK | FO4RemixPlugin.dll (headers only) |

Binaries built from this repository contain miniz and MinHook code; their
notices above must ship with them. Every hook goes through MinHook, unmodified
(`src/hook_chain.cpp`); the HookChainTest probe (`src/hook_chain_probe.cpp`)
also calls MinHook's Hacker Disassembler Engine (`hde64.h`), which is part of
the same library and notice. The standalone test (`tests/hook_chain`) builds
MinHook's sources from the plugin's configure or a fresh clone; it is not
shipped.

The session report's zip writer (`src/report/zip_store.cpp`) is the plugin's own
(the published ZIP format); its deflate is miniz's low-level compressor
(`tdefl`). The reporting kit (`src/report`, `src/reporter`) is ported from the
Fallout: New Vegas RTX wrapper (same owner, MIT).

## miniz

```
Copyright 2013-2014 RAD Game Tools and Valve Software
Copyright 2010-2014 Rich Geldreich and Tenacious Software LLC

All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

## MinHook

```
MinHook - The Minimalistic API Hooking Library for x64/x86
Copyright (C) 2009-2017 Tsuda Kageyu.
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

 1. Redistributions of source code must retain the above copyright
    notice, this list of conditions and the following disclaimer.
 2. Redistributions in binary form must reproduce the above copyright
    notice, this list of conditions and the following disclaimer in the
    documentation and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
"AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER
OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

The Hacker Disassembler Engine 32 C and 64 C portions (Copyright (c)
2008-2009, Vyacheslav Patkov) are under the same BSD 2-Clause terms; the full
text is in MinHook's `LICENSE.txt`.
