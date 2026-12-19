# Unity Hub

This module installs Unity Technologies' Unity Hub 4.0.3 Linux x64 package. Its files, including the vendor's notices, stay as supplied. Nix-ld supplies the Linux loader and libraries for the Hub, its URL handler and the Editor it starts.

## Use

Open Unity Hub from Development or run `unityhub`. Settings, Appearance, Language offers Russian. Kyrgyz is absent from the vendor's Hub language list. The vendor's Editor offers neither language. [Unity's language list](https://docs.unity.com/en-us/hub/add-editor-language)

Publish this system and its Hub only through the private cache. The owner reviews the software terms, signs in to Unity and selects an eligible license. [Unity Terms of Service](https://unity.com/legal/terms-of-service) [Unity Editor Software Terms](https://unity.com/legal/editor-terms-of-service/software)

### The Editor on the Lenovo

Use Unity 6.3 LTS, release 6000.3.30f1. Install the base Editor for a 3D project and its Linux Mono player. Leave optional platform modules unchecked. The Linux IL2CPP module is for a separate IL2CPP build. Unity lists an archive of 4.25 GiB and an installed size of 8.16 GiB for the base Linux Editor. [Unity release](https://unity.com/releases/editor/whats-new/6000.3.30f1) [Unity release sizes](https://services.api.unity.com/unity/editor/release/v1/releases?limit=1&version=6000.3.30f1&platform=LINUX&architecture=X86_64)

After the game has been installed and its peak recorded, create writable directories for the Editor, downloads and projects on the Lenovo's data partition. The home is backed by that partition on the installed system. Run `sh nix/apps/unity/check-editor.sh EDITORS DOWNLOADS PROJECTS` in the desktop session before starting the download. It checks for 19 GiB free and prints the renderer and OpenGL version. Compare the renderer with Unity's Linux requirements. Over the remote desktop the Editor has the GPU only where that desktop draws on it, as [rdp/Readme.md](../../../rdp/Readme.md#use) says; elsewhere its OpenGL is llvmpipe's, on the processor. The plan measured OpenGL 4.6 and Vulkan 1.2 on the Lenovo's Intel HD 4400. Unity's supported Linux GPU list names AMD and NVIDIA, and its supported distributions and desktop differ from this system. The successful Editor build therefore needs a trial on the Lenovo. [Unity system requirements](https://docs.unity.com/en-us/engine/6000.3/manual/get-started/install-and-upgrade/getting-started-installing-unity/system-requirements)

Set the three checked directories in the Hub under Settings, Projects and Installs. On the vendor release page choose Install for 6000.3.30f1 and let the Hub open the link. Check the version and destinations in the Hub before accepting the download. [Hub settings](https://docs.unity.com/en-us/hub/settings) [Vendor installation procedure](https://docs.unity.com/en-us/hub/add-editor)

### The Editor on a desktop of its own

`editor.sh` opens a project in the Editor as its account, as root and with nobody signed in, on a desktop that no screen shows: labwc's headless output with Xwayland, drawn on a render node, as a remote session's desktop is. It keeps the Editor's log, pictures every 15 s and the files under `/dev/dri` that the desktop and the Editor hold. The Editor writes its log to the run's directory, so the account's own `Editor.log` stays as it is. The run stops at once if the account connects by remote desktop or SSH meanwhile. The script's opening comment gives the options, outputs and status. On the Lenovo, from the Mac:

    ssh -i "$(sh tools/flow/machine_key.sh)" root@LENOVO 'sh -s -- -r OWNER ~OWNER/Ball /data/trial/unity 420' < nix/apps/unity/editor.sh

`-r` gives the Editor the remote desktop's configuration directory, `~/.config/rdp-xfce`, where a Unity started by remote desktop keeps its settings and licence. Without a licence the Editor asks for a sign-in, which only the owner gives.

## Tests

In the Linux reference, `unityhub` opened its English software terms as the desktop user. The program registered both URL schemes and also opened when started by the executable named in its generated desktop entry. The terms gate Projects, Installs and the language setting. Keep the reference without an Editor.

On Rach2 in QEMU, Hub 4.0.3 opened its English software terms within 40 seconds, holding 0.26 GiB resident, with its icon in the panel's tray. Agree stays off until the terms are scrolled to the end, and Disagree ends the Hub. Its translations are English, French, German, Japanese, Korean, Russian, Spanish and Chinese, simplified and traditional.

On the Lenovo, on 2026-12-17, the Hub opened its software terms. `check-editor.sh` found 69 GiB free on the data partition and named `Mesa Intel(R) HD Graphics 4400 (HSW GT2)` with OpenGL 4.6. No terms were accepted and no Editor was installed.

At the Lenovo sitting, the owner signs in, installs the selected Editor and opens a small 3D project. Add a cube to the scene, enter and leave Play mode, save the scene, close the Editor and reopen the project. Build a Linux player for that scene and run it. Record the renderer, peak storage during installation, memory use and whether the saved project reopened.

`editor.sh` ran in the Linux reference with `reference.nix`, which gives the guest a second GPU, virtio-gpu-gl on the host's llvmpipe. A stand-in for the Editor at the Hub's install path wrote the renderer to its log, left a helper in a session of its own, as the licensing client does, and ran glxgears. On the virgl node, labwc, Xwayland and the stand-in held `renderD129`, and the log and `glxinfo` named `virgl`, accelerated. With `-n pixman` they held no node and named llvmpipe. The stand-in's PulseAudio default sink was the runner's null sink. Each run removed the helper and its scratch and left the account's own desktop running. An SSH login of the account 45 s into a run stopped it with status 3.
