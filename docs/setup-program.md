# The setup program (FO4RTX-Setup.exe)

A release is larger than the 2 GB that GitHub allows for one file, so it is published in parts. `FO4RTX-Setup.exe` puts them together again:

1. The person puts the program into a folder and downloads the parts into the same folder (**Open the download page**). If the release has a direct
   address, the program downloads missing parts itself and goes on where an interrupted download stopped.
2. They choose **Vortex, or a manual install** or **Mod Organizer 2 (with Root Builder)**.
3. The program checks every part (SHA-256), downloads a damaged one once more, and makes one zip. Then it reads the zip back from the drive and
   compares it with what it wrote. They install the zip with their mod manager like any other mod.

When something goes wrong, a window says what, and **Copy the report** puts the report on the clipboard, as a file and as text. A lost connection is tried
again by itself. **Check a zip** says whether a zip is one of the finished ones, whole and undamaged.

It writes `FO4RTX-Setup-report.txt` beside itself (or into the temp folder when it cannot write there): the Windows build, the drive's kind and free
space, the state of each part, the size and SHA-256 of the finished zip, and the error if there was one. The name of the person's own folder is left
out. Nothing is sent: a person who needs help sends the file. The same parts always give the same zip, so its SHA-256 can be compared.

The parts are laid out like the game folder. For Mod Organizer 2 the contents of `Data` go to the top of the zip and the game folder's files go under
`Root`. The packed files are copied as they are, so making the zip takes about as long as copying it. From 4 GB on the finished
zip uses the Zip64 fields; a smaller one is the same as without them. A drive with FAT32 cannot hold a zip of 4 GB, and the program says so first.

The program does not install anything, does not look for the game, and reads only the folder it is shown.

## Build

`src/setup/build.sh <parts.txt> <output folder>` cross-builds it in a few seconds. `parts.txt` becomes part of the program:

```
zip FO4-RTX-Remix-alpha-1.4.0
page https://example.com/where-people-download
direct https://example.com/files/
part FO4-RTX-Remix-alpha-1.4.0-1-Core.zip 632000000 <sha256>
made vortex 3392000000 <sha256>
made mo2 3392000000 <sha256>
```

`made` is what the finished zips have to be. Build once without these lines, make both zips, check them, then build again with their sizes and SHA-256.

`direct` is optional: the address in front of a part's name, for hosts that need no sign-in. Never put a token or password into it, because everybody who
has the program can read it.

Without a window: `FO4RTX-Setup.exe /make vortex|mo2 [/parts <folder>] [/out <folder>]`. The exit code is 0 when the zip was made. `/check <zip>` checks a zip,
`/version` prints the version.

## Versions

The program has its own version (`src/setup/version.h`), shown in the title of its window, in the report and in the properties of the file.

- **1.2.0** (alpha 1.4.1): finished zips of 4 GB and more, and a clear message when the drive cannot hold one.
- **1.1.0** (2026-12-27): a report file, a window for errors with **Copy the report**, **Check a zip**, a check of the finished zip on the drive, a second
  download of damaged parts, new tries after a lost connection, a check of the free space before the download, no sleep while it works, the version.
- **1.0.0** (2026-12-27): the first one, published with alpha 1.4.0. It shows no version and writes no report.
