<div align="center">

# 3D Model Thumbnail Generator

### STL, OBJ, STEP, FBX, 3MF, glTF / GLB and USDZ thumbnails in Windows Explorer

See the real 3D model as the file icon in **Windows File Explorer** and in every Open / Save dialog, instead of a blank page.<br>
One EXE for Windows 10 and Windows 11 (64-bit, plus a 32-bit edition). No GPU, no .NET, no VC++ runtime, no extra viewer needed.

![Windows 10 | 11](https://img.shields.io/badge/Windows-10%20%7C%2011-0078D6?logo=windows&logoColor=white)
![STL OBJ STEP FBX 3MF glTF USDZ](https://img.shields.io/badge/STL%20%C2%B7%20OBJ%20%C2%B7%20STEP%20%C2%B7%20FBX%20%C2%B7%203MF%20%C2%B7%20glTF%20%C2%B7%20USDZ-thumbnails-2563eb)
![No GPU needed](https://img.shields.io/badge/GPU-not%20needed-16a34a)
![One EXE](https://img.shields.io/badge/one%20EXE-everything%20inside-7c3aed)

**[Download](../../releases/latest)** &nbsp;·&nbsp; [Supported formats](#supported-3d-file-formats) &nbsp;·&nbsp; [How it works](#how-it-works) &nbsp;·&nbsp; [Is it working?](#is-it-working-the-built-in-check) &nbsp;·&nbsp; [FAQ](#faq)

<img src="docs/stl-obj-fbx-thumbnails-in-windows-explorer.gif" width="860" alt="STL, OBJ and FBX thumbnails in Windows File Explorer: plain icons first, then the real 3D models, made by 3D Model Thumbnail Generator">

</div>

## Supported 3D file formats

| Format | What is shown |
|---|---|
| **STL** `.stl` | binary + ASCII, streamed (huge files are fine) |
| **OBJ** `.obj` | Wavefront OBJ, up to ~300 MB tested |
| **STEP** `.step` / `.stp` | AP203 / 214 / 242 CAD models, up to ~310 MB tested |
| **FBX** `.fbx`, `.fpx` | Autodesk FBX, binary + ASCII |
| **3MF** `.3mf` | plain 3MF and Bambu Studio / OrcaSlicer / PrusaSlicer projects: filament colours, painted faces, plate 1 |
| **glTF / GLB** `.gltf`, `.glb` | textures (PNG / JPEG / WebP), vertex colours, Meshopt, quantized meshes, instancing |
| **USDZ** `.usdz` | binary + text layers, UsdPreviewSurface / MaterialX colours and textures |

Need SVG, EPS, AVIF, WebP, HEIC, camera RAW, PSD or 600+ other types too? See
**[Ultimate Thumbnail Generator](https://github.com/studiobekasin/ultimate-thumbnail-generator)**, the second app of this
project: it contains this 3D renderer plus decoders for every other kind of file. Use one of the two, not both.

## Download and run

1. Download **`3D-Model-Thumbnail-Generator-64-bit.exe`** from the [Releases](../../releases/latest) page
   (`3D-Model-Thumbnail-Generator-32-bit.exe` for 32-bit Windows 10). It is a single file; everything is inside.
2. Double-click it, press **Install / Update**, accept the one administrator prompt.
3. In Explorer switch the folder to **Medium icons or larger**. Thumbnails appear as you browse.
4. The window checks the result by itself: the line under *Status* says **✓ Thumbnails work** (see [below](#is-it-working-the-built-in-check)).

Other buttons: **Uninstall** (restores the thumbnail handlers it replaced), **Reset icon cache**,
**Save / Restore desktop layout**.

Command line: `3D-Model-Thumbnail-Generator-64-bit.exe /install` (also `/uninstall`, `/reset`, `/save-layout`, `/restore-layout`, `/check <report.txt>`).

## How it works

```mermaid
flowchart LR
    A["Windows File Explorer<br/>or any Open / Save dialog"] -->|"needs a picture<br/>for part.step"| B["Windows<br/>thumbnail cache"]
    B -->|"handler registered<br/>for .step"| C["TotalThumbs64.dll<br/>thumbnail handler"]
    C --> D["format loader<br/>STL · OBJ · STEP · FBX · 3MF · glTF · USDZ"]
    D --> E["software renderer<br/>on the CPU"]
    E --> F["the thumbnail"]
    F --> B
```

- **Explorer asks, Windows caches.** When Explorer needs a picture for a file it asks the Windows thumbnail cache, which runs the
  *thumbnail handler* registered for the type (a native C++ COM `IThumbnailProvider`) in Explorer's isolated thumbnail process
  and keeps the picture. A broken file can never crash Explorer.
- **The model is really loaded and drawn**: the loader reads the geometry (and colours / textures where the format has them),
  the camera frames the model, and a software renderer draws it with lighting on the CPU. No graphics card or driver is involved.
- **The file's content decides.** A model that can't be parsed gets a grey placeholder cube with an extension badge. Files that only
  share the extension (a C++ compiler `.obj`) keep their normal icon.
- **It stays working.** The handler is registered at every level Windows checks (user and machine, extension and
  SystemFileAssociations, any ProgID that tries to shadow it), the handlers it replaced are backed up, and a scheduled task
  (*TotalThumbs Repair*, 2 minutes after sign-in and daily) claims the types back when a slicer, PowerToys or an update takes them.
- **`.gltf` with separate `.bin` / texture files** needs the file's folder, which Windows does not allow inside the isolated
  process; it is rendered by a helper process (`TotalThumbsRender.exe`) that is killed after 30 s.

## Is it working? The built-in check

Every time the window opens (and after Install, Uninstall and Reset) it checks in the background that Explorer thumbnails
really work:

1. It writes three small test models (STL, OBJ and glTF) to a temporary folder.
2. It asks the **Windows thumbnail cache** for their thumbnails, the way Explorer does, forcing the handler to run now and
   keeping nothing in the cache.
3. It looks at the pictures that come back (a missing or blank picture is a failure), checks which program shows each of
   the 10 extensions, and deletes the test files.

The result is shown under *Status*: **✓ Thumbnails work**, **! N types are shown by another program** (with a link that takes
them back), or **✗** with the reason (handler missing, DLL that cannot load, policy, *Always show icons, never thumbnails*)
and a link that repairs it. The details are written to the log. From the command line:

```
3D-Model-Thumbnail-Generator-64-bit.exe /check report.txt      (exit code 0 = thumbnails work)
```

## FAQ

**How do I see STL thumbnails in Windows 11 or Windows 10?**<br>
Install 3D Model Thumbnail Generator and set Explorer to *Medium icons* or larger. STL, OBJ, STEP, FBX, 3MF, glTF / GLB and
USDZ files then show the model.

**Why do my STL / 3MF / OBJ / STEP files show a blank icon in File Explorer?**<br>
Windows has no thumbnail handler for most 3D formats. This program installs its own handler for all of them; the built-in
check tells you whether Windows uses it.

**Does it show 3MF projects from Bambu Studio, OrcaSlicer and PrusaSlicer with colours?**<br>
Yes: filament colours, painted (multi-colour) faces and plate 1 of multi-plate projects. If the model can't be read, the
thumbnail saved in the project is shown instead.

**Does it replace PowerToys' STL thumbnails or my slicer's?**<br>
Yes, for these 10 extensions. The replaced handlers are backed up and come back when you uninstall. To stop PowerToys
re-registering, turn off *PowerToys > File Explorer add-ons > Stereolithography (.stl)*.

**Does it need a graphics card?**<br>
No. The models are rendered on the CPU.

## Desktop icons stay where you put them

Refreshing thumbnails means resetting Explorer's icon cache and restarting Explorer, which normally scatters the
desktop icons. Before every restart the app reads the live position of each desktop icon and puts each one back
afterwards. Snapshots are kept in `%LOCALAPPDATA%\TotalThumbs` (latest + the last 5).

## Limits

**Platform**
- Windows 10 / 11. The 64-bit edition also registers a 32-bit handler, so 32-bit programs' Open / Save dialogs show
  thumbnails too. The 32-bit edition is only for 32-bit Windows (on 64-bit Windows it asks for the 64-bit one).
  Not for macOS / Linux.
- Install needs administrator rights (one UAC prompt); the app itself starts as a normal user.
- The exe is **not code-signed**, so Windows SmartScreen may warn ("Windows protected your PC" > *More info* > *Run anyway*).
  Check the download against `SHA256SUMS.txt` from the release if you want to be sure.

**Thumbnails**
- Explorer only shows thumbnails in **Medium icons view or larger**.
- Cloud-only files (OneDrive "online-only") are not thumbnailed until they are downloaded.
- **Draco-compressed glTF meshes are not supported** (a placeholder cube is shown).
- A model that can't be parsed gets a grey placeholder cube with an extension badge instead of a real render.
- Non-3D files that share an extension (C++ compiler `.obj` files) keep their normal icon.
- `.gltf` with separate `.bin` / texture files is rendered by a helper process (`TotalThumbsRender.exe`), killed after 30 s.
- Thumbnails are static software renders of the model; there is no interactive viewer.
- Other thumbnail handlers (slicers, PowerToys) may try to take the extensions back. A scheduled task
  (`TotalThumbs Repair`, 2 min after logon and daily) re-claims them. To stop PowerToys re-registering, turn off
  *PowerToys > File Explorer add-ons > Stereolithography (.stl)*.

**Desktop icon restore**
- Restores icons by **name**: icons renamed, new or deleted since the snapshot are left where Windows puts them.
- Does nothing when **"Auto arrange icons"** is on (Windows places the icons itself then).
- Needs PowerShell of the same bitness as Windows (the installer uses that one) and a visible desktop icon list; if the desktop isn't available the reset still runs, just without restoring.
- Only positions saved *before* the restart can be restored — a layout that was already scattered stays scattered.
  Use **Save desktop layout** while your desktop looks right.
- Changing screen resolution / scaling between save and restore can make saved coordinates not fit the screen.
- Install, Uninstall and Reset **restart Explorer**: open folder windows close and the taskbar flickers for a few seconds.

## Build from source

Requirements: Visual Studio 2022 (C++ desktop workload) and CMake.

```powershell
.\build.ps1            # 64-bit + 32-bit DLLs, render helpers -> build64\, build32\, dist\
.\build-installer.ps1  # release\3D-Model-Thumbnail-Generator-64-bit.exe and -32-bit.exe (+ SHA256SUMS.txt)
```

`build-installer.ps1` only needs the .NET Framework C# compiler that ships with Windows.

| Path | What |
|---|---|
| `src/` | thumbnail provider + format loaders + software renderer (C++17) |
| `installer/` | install / uninstall / repair / cache-reset / desktop-layout PowerShell scripts |
| `setup/` | the single-exe launcher (WinForms, C#) and the thumbnail check (`ThumbCheck.cs`) |
| `tools/` | `thumbtest.exe` (renders a file to PNG exactly as Explorer would) and the render helper |
| `docs/` | the GIF and pictures of this page, made from real thumbnails (`tools/readme_media.py` in [Ultimate Thumbnail Generator](https://github.com/studiobekasin/ultimate-thumbnail-generator)) |
| `DESKTOP-LAYOUT-PROMPT.md` | prompt describing the desktop-layout feature |

## License

MIT License, see [LICENSE](LICENSE): free to use, change and share, also commercially, as long as the copyright
notice and the license text stay with every copy. `src/earcut.h` is a port of
[mapbox/earcut](https://github.com/mapbox/earcut) and keeps its ISC license notice.
