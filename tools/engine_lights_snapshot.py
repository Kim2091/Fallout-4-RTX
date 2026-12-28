"""Read-only snapshot of Fallout 4's ShadowSceneNode light lists (1.11.191).

Layout (from FO4-Remix src/bs_extraction.cpp):
  ShadowSceneNode* at Fallout4.exe+0x3E475A0
  +0x158 BSTArray<BSLight*> non-shadow (data ptr, size u32 at +0x10)
  +0x170 BSTArray<BSLight*> shadow
  BSLight +0xB8 NiLight*, +0x17C engine-off byte
  NiLight: world translate +0xA0, diffuse +0x12C (rgb), radius +0x138, fade +0x144
  NiAVObject: name BSFixedString at +0x10 (entry, chars at +0x18), parent +0x28
Uses ReadProcessMemory only: never suspends or writes the target.
"""
import ctypes, ctypes.wintypes as wt, json, struct, sys, time

PROCESS_VM_READ = 0x10
PROCESS_QUERY_INFORMATION = 0x400
k32 = ctypes.WinDLL("kernel32", use_last_error=True)
psapi = ctypes.WinDLL("psapi", use_last_error=True)


def find_pid(name):
    arr = (wt.DWORD * 4096)()
    needed = wt.DWORD()
    psapi.EnumProcesses(arr, ctypes.sizeof(arr), ctypes.byref(needed))
    for pid in arr[: needed.value // 4]:
        h = k32.OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, False, pid)
        if not h:
            continue
        buf = ctypes.create_unicode_buffer(260)
        if psapi.GetModuleBaseNameW(h, None, buf, 260) and buf.value.lower() == name.lower():
            return pid, h
        k32.CloseHandle(h)
    return None, None


def module_base(h):
    mods = (wt.HMODULE * 1024)()
    needed = wt.DWORD()
    psapi.EnumProcessModules(h, mods, ctypes.sizeof(mods), ctypes.byref(needed))
    return mods[0]  # main module first


def rd(h, addr, n):
    buf = ctypes.create_string_buffer(n)
    got = ctypes.c_size_t()
    if not addr or not k32.ReadProcessMemory(h, ctypes.c_void_p(addr), buf, n, ctypes.byref(got)) or got.value != n:
        return None
    return buf.raw


def ptr(h, a):
    b = rd(h, a, 8)
    return struct.unpack("<Q", b)[0] if b else 0


def name_of(h, obj):
    entry = ptr(h, obj + 0x10)
    if not entry:
        return ""
    raw = rd(h, entry + 0x18, 96)
    if not raw:
        return "?"
    return raw.split(b"\0", 1)[0].decode("latin-1", "replace")


def main():
    pid, h = find_pid("Fallout4.exe")
    if not h:
        print("Fallout4.exe not running")
        return 1
    base = module_base(h)
    ssn = ptr(h, base + 0x3E475A0)
    out = {"time": time.strftime("%Y-%m-%d %H:%M:%S"), "pid": pid, "base": hex(base), "ssn": hex(ssn), "lights": []}
    for arr_off, shadow in ((0x158, False), (0x170, True)):
        data = ptr(h, ssn + arr_off)
        sz = rd(h, ssn + arr_off + 0x10, 4)
        size = struct.unpack("<I", sz)[0] if sz else 0
        if not data or size > 4096:
            continue
        for i in range(size):
            bs = ptr(h, data + i * 8)
            if not bs:
                continue
            ni = ptr(h, bs + 0xB8)
            if not ni:
                continue
            off = rd(h, bs + 0x17C, 1)
            pos = rd(h, ni + 0xA0, 12)
            col = rd(h, ni + 0x12C, 12)
            rad = rd(h, ni + 0x138, 4)
            fade = rd(h, ni + 0x144, 4)
            parent = ptr(h, ni + 0x28)
            gp = ptr(h, parent + 0x28) if parent else 0
            out["lights"].append({
                "shadow": shadow,
                "bsLight": hex(bs), "niLight": hex(ni),
                "engineOff": bool(off and off[0]),
                "pos": [round(v, 2) for v in struct.unpack("<3f", pos)] if pos else None,
                "diffuse": [round(v, 4) for v in struct.unpack("<3f", col)] if col else None,
                "radius": round(struct.unpack("<f", rad)[0], 2) if rad else None,
                "fade": round(struct.unpack("<f", fade)[0], 4) if fade else None,
                "name": name_of(h, ni),
                "parent": name_of(h, parent) if parent else None,
                "grandparent": name_of(h, gp) if gp else None,
            })
    k32.CloseHandle(h)
    path = sys.argv[1] if len(sys.argv) > 1 else "engine_lights.json"
    with open(path, "w") as f:
        json.dump(out, f, indent=1)
    on = [l for l in out["lights"] if not l["engineOff"]]
    print(f"ssn={out['ssn']} lights={len(out['lights'])} on={len(on)} -> {path}")
    for l in on[:60]:
        print(f"{'S' if l['shadow'] else ' '} pos={l['pos']} r={l['radius']} fade={l['fade']} col={l['diffuse']} "
              f"name={l['name']!r} parent={l['parent']!r} gp={l['grandparent']!r}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
