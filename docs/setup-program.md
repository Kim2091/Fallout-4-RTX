# The setup program (FO4RTX-Setup.exe)

A release is larger than the 2 GB that GitHub allows for one file, so it is published in parts. `FO4RTX-Setup.exe` puts them together again:

1. The person puts the program into a folder and downloads the parts into the same folder (**Open the download page**). If the release has a direct
   address, the program downloads missing parts itself and goes on where an interrupted download stopped.
2. They choose **Vortex, or a manual install** or **Mod Organizer 2 (with Root Builder)**.
3. The program checks every part (SHA-256) and makes one zip, which they install with their mod manager like any other mod.

The parts are laid out like the game folder. For Mod Organizer 2 the contents of `Data` go to the top of the zip and the game folder's files go under
`Root`. The packed files are copied as they are, so making the zip takes about as long as copying it. The finished zip must stay under 4 GB.

The program does not install anything, does not look for the game, and reads only the folder it is shown.

## Build

`src/setup/build.sh <parts.txt> <output folder>` cross-builds it in a few seconds. `parts.txt` becomes part of the program:

```
zip FO4-RTX-Remix-alpha-1.4.0
page https://example.com/where-people-download
direct https://example.com/files/
part FO4-RTX-Remix-alpha-1.4.0-1-Core.zip 632000000 <sha256>
```

`direct` is optional: the address in front of a part's name, for hosts that need no sign-in. Never put a token or password into it, because everybody who
has the program can read it.

Without a window: `FO4RTX-Setup.exe /make vortex|mo2 [/parts <folder>] [/out <folder>]`. The exit code is 0 when the zip was made.
