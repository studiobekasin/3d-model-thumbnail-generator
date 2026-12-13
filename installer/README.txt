3D Model Thumbnail Generator - Windows Explorer thumbnails for 3D files
==============================================================

Formats: .stl (binary + ASCII), .obj, .step / .stp (AP203/214/242), .fbx (binary + ASCII), .fpx,
         .3mf, .glb / .gltf, .usdz
(.fpx is treated as FBX if it contains FBX data; FlashPix images show their embedded thumbnail.)

* 3MF: plain 3MF plus Bambu Studio / OrcaSlicer / PrusaSlicer projects - filament colours, painted
  (multi-colour) faces, components, plate 1 of multi-plate projects; modifier parts are hidden.
  If the model can't be read, the thumbnail embedded in the project is shown instead.
* glTF / GLB: textures (PNG / JPEG / WebP), vertex colours, Meshopt compression, quantized meshes,
  GPU instancing, skinned meshes in bind pose. Draco-compressed meshes are not supported.
  .gltf files with separate .bin / texture files are read from the file's folder. (Windows can't
  isolate a handler that needs the file's path, so for .gltf the work is done by TotalThumbsRender.exe,
  a separate process that is killed after 30 s; a broken file still can't crash Explorer.)
* USDZ: binary (crate) and text layers, references / payloads / variants inside the package,
  UsdPreviewSurface and MaterialX colours and textures, displayColor, basic shapes, point instancers.

Install:    double-click Install.cmd   (asks for admin once, then resets the icon cache)
Uninstall:  Apps & Features -> "3D Model Thumbnail Generator", or run Uninstall.cmd
Reset icon/thumbnail cache any time: ResetIconCache.cmd

Desktop icons stay where you put them
-------------------------------------
Resetting the cache has to restart Explorer, which can scatter desktop icons. So ResetIconCache.cmd
(and Install / Uninstall) first saves the live position of every desktop icon, and puts each one back
once Explorer is up again. Nothing to do on your side.
  SaveDesktopLayout.cmd     save the current icon positions now
  RestoreDesktopLayout.cmd  put the icons back to the last saved positions
Snapshots live in %LOCALAPPDATA%\TotalThumbs (desktop-layout.json + the last 5 in layout-backups\).
Skip it for one run:  reset-icon-cache.ps1 -NoLayoutRestore
Not applicable when "Auto arrange icons" is on (Windows places icons itself then).

How it stays working
--------------------
* Native C++ COM thumbnail provider, software renderer: no GPU, driver, .NET or VC++ runtime needed.
* Runs in Explorer's isolated thumbnail process - a corrupt file can never crash Explorer.
* Every file gets a thumbnail: if a model can't be parsed you get a grey placeholder cube + extension badge.
  Non-3D files that share an extension (C++ compiler .obj files) keep their normal icon.
* Registered at every level Windows checks (user + machine, extension + SystemFileAssociations,
  and any ProgID that tries to shadow it). Other formats on a shared ProgID are handed back to
  their original thumbnailer.
* A scheduled task "TotalThumbs Repair" re-claims the registration 2 minutes after every logon and
  daily, so slicers / PowerToys / app updates can't take the thumbnails back.
* Thumbnail cache is protected from Disk Cleanup / Storage Sense auto-purges.
* Huge files are fine (tested up to 310 MB STEP / 300 MB OBJ; STL is streamed, never fully loaded).

Settings
--------
Hide the extension badge:  reg add HKCU\Software\TotalThumbs /v ShowBadge /t REG_DWORD /d 0 /f
then run ResetIconCache.cmd.

Notes
-----
* Explorer shows thumbnails only in Medium icons view or larger.
* Cloud-only (OneDrive "online-only") files are not thumbnailed by Windows until downloaded.
* PowerToys has its own STL thumbnailer; TotalThumbs takes precedence, but you can switch off
  PowerToys > File Explorer add-ons > "Stereolithography (.stl)" to stop it re-registering.

Test tool:  thumbtest.exe <file> <out.png> [size]   renders exactly what Explorer will show.
