# Unity Hub

This module installs Unity Technologies' Unity Hub 4.0.3 Linux x64 package. Its files, including the vendor's notices, stay as supplied. Nix-ld supplies the Linux loader and libraries for the Hub, its URL handler and the Editor it starts.

## Use

Open Unity Hub from Development or run `unityhub`. Settings, Appearance, Language offers Russian. Kyrgyz is absent from the vendor's Hub language list. The vendor's Editor offers neither language. [Unity's language list](https://docs.unity.com/en-us/hub/add-editor-language)

Publish this system and its Hub only through the private cache. The owner reviews the software terms, signs in to Unity and selects an eligible license. [Unity Terms of Service](https://unity.com/legal/terms-of-service) [Unity Editor Software Terms](https://unity.com/legal/editor-terms-of-service/software)

### The Editor on the Lenovo

Use Unity 6.3 LTS, release 6000.3.30f1. Install the base Editor for a 3D project and its Linux Mono player. Leave optional platform modules unchecked. The Linux IL2CPP module is for a separate IL2CPP build. Unity lists an archive of 4.25 GiB and an installed size of 8.16 GiB for the base Linux Editor. [Unity release](https://unity.com/releases/editor/whats-new/6000.3.30f1) [Unity release sizes](https://services.api.unity.com/unity/editor/release/v1/releases?limit=1&version=6000.3.30f1&platform=LINUX&architecture=X86_64)

After the game has been installed and its peak recorded, create writable directories for the Editor, downloads and projects on the Lenovo's data partition. The home is backed by that partition on the installed system. Run `sh nix/apps/unity/check-editor.sh EDITORS DOWNLOADS PROJECTS` in the desktop session before starting the download. It checks for 19 GiB free and prints the renderer and OpenGL version. Compare the renderer with Unity's Linux requirements. Over the remote desktop the Editor has the GPU only where that desktop draws on it, as [rdp/Readme.md](../../../rdp/Readme.md#use) says; elsewhere its OpenGL is llvmpipe's, on the processor. The plan measured OpenGL 4.6 and Vulkan 1.2 on the Lenovo's Intel HD 4400. Unity's supported Linux GPU list names AMD and NVIDIA, and its supported distributions and desktop differ from this system. The successful Editor build therefore needs a trial on the Lenovo. [Unity system requirements](https://docs.unity.com/en-us/engine/6000.3/manual/get-started/install-and-upgrade/getting-started-installing-unity/system-requirements)

Set the three checked directories in the Hub under Settings, Projects and Installs. On the vendor release page choose Install for 6000.3.30f1 and let the Hub open the link. Check the version and destinations in the Hub before accepting the download. [Hub settings](https://docs.unity.com/en-us/hub/settings) [Vendor installation procedure](https://docs.unity.com/en-us/hub/add-editor)

Under the Universal Render Pipeline on OpenGL, the Editor draws the Scene view's red in bands two rows high on the Lenovo's HD 4400, as it does on Linux with Mesa's Intel drivers; its panels, gizmo and grid draw right. On Vulkan the Lenovo's Editor drew the Scene view right, on the HD 4400 through Mesa's Intel Vulkan driver, which warns that its support of Haswell is incomplete. The launcher therefore starts the Editor on Vulkan. Before the Hub starts, [vulkan.py](vulkan.py) adds `-force-vulkan` to the command-line arguments of each project in the Hub's list whose arguments choose no graphics API. The Hub keeps those arguments in `unityhub/projectsInfo.json` of the configuration directory, `~/.config` or a remote desktop's `~/.config/rdp-xfce`, shows them under the project's menu, Add command line arguments, and gives them to the Editor each time it opens the project. To keep a project on OpenGL, give it `-force-glcore` there: the launcher leaves alone a project whose arguments name a graphics API. Turning off Post-Processing and Skybox in the Scene view's effects menu also clears the bands on OpenGL, as Unity's users report; that was not tried here.

### The Editor on a desktop of its own

`editor.sh` opens a project in the Editor as its account, as root and with nobody signed in, on a desktop that no screen shows: labwc's headless output with Xwayland, drawn on a render node, as a remote session's desktop is. It keeps the Editor's log, pictures every 15 s and the files under `/dev/dri` that the desktop and the Editor hold. The Editor writes its log to the run's directory, so the account's own `Editor.log` stays as it is. The run stops at once if the account connects by remote desktop or SSH meanwhile. The script's opening comment gives the options, outputs and status. On the Lenovo, from the Mac:

    ssh -i "$(sh tools/flow/machine_key.sh)" root@LENOVO 'sh -s -- -r OWNER ~OWNER/Ball /data/trial/unity 420' < nix/apps/unity/editor.sh

`-r` gives the Editor the remote desktop's configuration directory, `~/.config/rdp-xfce`, where a Unity started by remote desktop keeps its settings and licence. Without a licence the Editor asks for a sign-in, which only the owner gives. `-c TITLE` closes each window of that title as it opens, such as the New Scene dialog that a project's saved layout may open over the Scene view. `-a ARG` adds ARG to the Editor's command line; `-a -force-vulkan` has it draw with Vulkan in place of OpenGL.

[`bands.py`](bands.py) measures whether a channel of a picture alternates in bands of rows: `python3 -I nix/apps/unity/bands.py shot-8.png X Y W H` averages each row of the rectangle and prints, for red, green and blue, the means of the rows by y modulo 4 and the mean difference between rows two apart and between neighbours. A channel in bands two rows high shows two of the four means far from the other two.

The Editor's text engine reads the system's fonts from `/usr/share/fonts`, which `default.nix` links to them.

## Limits

A project made or added while the Hub runs opens on OpenGL until the launcher runs again, which it does each time Unity Hub is opened from the menu, also while the Hub runs.

Vulkan cannot present to a desktop that wlroots draws with Pixman, as a remote desktop without `rach2.rdp.renderNode` is, and the Editor's window would not show there. On such a desktop, which sets `WLR_RENDERER=pixman`, the launcher adds nothing; a project that has `-force-vulkan` from another session needs `-force-glcore` there.

## Tests

In the Linux reference, `unityhub` opened its English software terms as the desktop user. The program registered both URL schemes and also opened when started by the executable named in its generated desktop entry. The terms gate Projects, Installs and the language setting. Keep the reference without an Editor.

On Rach2 in QEMU, Hub 4.0.3 opened its English software terms within 40 seconds, holding 0.26 GiB resident, with its icon in the panel's tray. Agree stays off until the terms are scrolled to the end, and Disagree ends the Hub. Its translations are English, French, German, Japanese, Korean, Russian, Spanish and Chinese, simplified and traditional.

On the Lenovo, on 2026-12-17, the Hub opened its software terms. `check-editor.sh` found 69 GiB free on the data partition and named `Mesa Intel(R) HD Graphics 4400 (HSW GT2)` with OpenGL 4.6. No terms were accepted and no Editor was installed.

At the Lenovo sitting, the owner signs in, installs the selected Editor and opens a small 3D project. Add a cube to the scene, enter and leave Play mode, save the scene, close the Editor and reopen the project. Build a Linux player for that scene and run it. Record the renderer, peak storage during installation, memory use and whether the saved project reopened.

`editor.sh` ran in the Linux reference with `reference.nix`, which gives the guest a second GPU, virtio-gpu-gl on the host's llvmpipe. A stand-in for the Editor at the Hub's install path wrote the renderer to its log, left a helper in a session of its own, as the licensing client does, and ran glxgears. On the virgl node, labwc, Xwayland and the stand-in held `renderD129`, and the log and `glxinfo` named `virgl`, accelerated. With `-n pixman` they held no node and named llvmpipe. The stand-in's PulseAudio default sink was the runner's null sink. Each run removed the helper and its scratch and left the account's own desktop running. An SSH login of the account 45 s into a run stopped it with status 3.

On the Lenovo, on 2026-12-19, `editor.sh -r` opened the owner's 3D project in Editor 6000.7.1f1 on `renderD128`. The Editor's log named `Mesa Intel(R) HD Graphics 4400 (HSW GT2)`, OpenGL 4.6 core profile with a 4.5 context, and `glxinfo` called the renderer accelerated; labwc, Xwayland and the Editor held the node. No sign-in or activation was asked. Without `/usr/share/fonts` the Editor ended on a null pointer in `FontAsset::GetLineGap` as its window opened, with only its menu bar drawn, and the kernel wrote a core of 22 GB into the project. Given the fonts as `default.nix` links them, through a mount namespace of the run, the main window drew in full, and with `-c 'New Scene'` the Scene view drew its grid, gizmo and toolbars. The scene itself drew wrong: its red channel alternates between about 190 and 6 in bands two rows high, while green and blue are smooth. The GPU's reset counts stayed at 0 and the kernel logged nothing from the GPU. This is Unity's fault under URP on OpenGL with Mesa's Intel drivers, which Linux has too ([upstream.md](../../../dev-log/92-apps/upstream.md#unitys-editor-draws-its-scene-views-red-in-bands-under-urp-on-opengl-with-mesas-intel-drivers)). `tests/graphics/lenovo/tilecheck.c` read every tiled target back right on the HD 4400, and with `-a -force-vulkan` the same project's Scene view drew right on the HD 4400 through Mesa's Intel Vulkan driver, with no bands in any channel from the 3rd minute to the 5th and the reset counts at 0. With `-n pixman` the Editor named llvmpipe, and its window was still black after 240 s.
