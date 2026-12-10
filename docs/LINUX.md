# NitLink on Linux

The Linux build previews SDR video from capture devices exposed by the host kernel as V4L2 video capture nodes. It supports raw and MJPEG input, manual capture mode selection, audio input routing with volume and mute, fullscreen, and PNG screenshots. The Linux audio backend uses PulseAudio or PipeWire's PulseAudio-compatible server.

## Build a Flatpak

Install Flatpak and Flatpak Builder using your distribution's package manager. On CachyOS with the system Flathub remote, you can install the GNOME runtime and SDK from that remote with these commands.

```sh
sudo pacman -S --needed flatpak-builder
flatpak install --system flathub org.gnome.Platform//51 org.gnome.Sdk//51
```

Then build from the project root and install NitLink for your user.

```sh
flatpak-builder --user --force-clean --repo=repo --install build-dir packaging/flatpak/io.github.nitlink_dev.NitLink.json
flatpak run io.github.nitlink_dev.NitLink
```

If you keep Flathub and the SDK in your user installation, run these commands from the project root.

```sh
flatpak-builder --user --install-deps-from=flathub --force-clean --repo=repo --install build-dir packaging/flatpak/io.github.nitlink_dev.NitLink.json
flatpak run io.github.nitlink_dev.NitLink
```

To configure a user Flathub remote, run `flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo`.

To create a bundle you can share, export the build for the target CPU architecture.

```sh
flatpak build-bundle --runtime-repo=https://flathub.org/repo/flathub.flatpakrepo repo NitLink.flatpak io.github.nitlink_dev.NitLink
flatpak install --user ./NitLink.flatpak
```

The manifest uses GNOME Platform 51. It requests access to host device nodes for direct V4L2 capture and uses the PulseAudio socket for audio input and output. The host still needs a Linux driver for the card and must grant your desktop session permission to open it. [Flatpak sandbox permissions](https://docs.flatpak.org/en/latest/sandbox-permissions.html)

## Build without Flatpak

Install a C++20 compiler, CMake, pkg-config, and the GTK 3, WebKitGTK 4.1, JSON-GLib, Wayland client, Wayland protocols and scanner, GStreamer core, GStreamer base, and GStreamer Wayland development packages. Install the GStreamer plugins providing `v4l2src`, `jpegdec`, `pulsesrc`, and `pulsesink`. These are part of GStreamer Good upstream. Experimental HDR10 also needs GStreamer 1.28 or later and the GStreamer Bad plugin providing `waylandsink`. Some distributions split them into separate packages.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/src/linux/nitlink
```

## Use the viewer

Press **F1** or click the settings button to open NitLink’s right-hand settings sidebar. Press **F1** or **Esc** to close it. NitLink opens the last selected card or starts the first recognized capture card on a fresh install. **Automatic (capture card)** under **Audio** pairs the matching input. Choose an explicit input or **Off** to override it. If a saved card is disconnected, NitLink waits for it to reconnect. Devices whose names do not identify them as capture cards can be selected manually under **Video**. Leave **Capture mode** on **Automatic** to let the card and GStreamer negotiate. If a preset fails, switch back to **Automatic** or choose a mode supported by both the card and the HDMI source. Use **Refresh devices** after plugging in a device. Press **F11** to toggle fullscreen, **Esc** to exit it, or **Ctrl+S** to save a PNG.

The selected capture card and mode, audio choice, mute, volume, low-latency mode, HDR and Adaptive Sync preferences, and window size and state are saved in `$XDG_CONFIG_HOME/nitlink/viewer.ini`. For the Flatpak, this is normally `~/.var/app/io.github.nitlink_dev.NitLink/config/nitlink/viewer.ini`. Preferences from earlier Linux builds are read automatically. Windows configuration uses a different backend and file format.

The Linux viewer currently lacks source-aware pacing, NIS upscaling, card-specific HDMI detection and signal handling, picture-in-picture, Discord presence, and Windows-specific settings. Capture and latency depend on the Linux driver and supported formats. The hardware results in the main README cover Windows.

## Preview latency

**Low latency** is on by default. Each captured frame wakes the UI as it arrives, and the viewer holds only the latest frame for display. Turn the option off in Settings or with **Alt+L** to let GStreamer time the video sink against the capture clock. The desktop compositor, capture card, and driver can still buffer frames. A change in software scheduling does not establish an HDMI-to-screen latency figure.

To compare the modes, film a moving frame counter on both the source display and the NitLink preview. Compare several pairs at the same capture format, refresh rate, and desktop mode. For high-resolution feeds, also check whether the driver negotiated a raw or MJPEG format. The settings menu shows the negotiated capture format and frame rate after the first frame.

## HDR10 and Adaptive Sync

Enable **HDR** in the Video pane or press **Alt+H** to try the experimental P010 HDR10 path. Use a native Wayland session, enable HDR on the target display in your desktop settings, and set the HDMI source to HDR10. The card and driver must provide a P010 stream tagged as BT.2020/PQ. On compositors that accept 10-bit RGB shared buffers instead of P010, NitLink converts the pixel layout while keeping BT.2020/PQ. If negotiation fails or no HDR frame arrives, NitLink returns to the SDR preview. HDR screenshots and hardware-specific HDR controls are still unavailable on Linux.

Variable refresh rate is controlled by the compositor and display. Enable Adaptive Sync for your display and try NitLink in fullscreen with **F11**. With **Adaptive Sync hint** enabled, NitLink identifies active fullscreen capture as game content on compositors that support the Wayland content-type protocol. The compositor chooses whether to use VRR. The preview is driven by the capture stream. It does not estimate game cadence when the capture card repeats frames. Use the monitor’s refresh-rate readout to verify whether VRR is active.
