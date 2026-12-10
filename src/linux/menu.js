(() => {
    // Adapt the WebView2 messages used by the shared settings menu to WebKitGTK.
    const messages = new EventTarget();
    const post = (action, value) => window.webkit.messageHandlers.nitlink.postMessage({ action, value });
    window.chrome = { webview: {
        postMessage: payload => post(payload.action, payload.value),
        addEventListener: (...args) => messages.addEventListener(...args)
    } };

    window.nitlinkReceive = data => {
        messages.dispatchEvent(new MessageEvent('message', { data }));
        const state = data.state;
        if (!state || !document.getElementById('linux-video')) return;

        const updateList = (id, options, selected) => {
            const picker = document.getElementById(id);
            const listKey = JSON.stringify(options);
            if (picker.dataset.options !== listKey) {
                picker.replaceChildren(...options.map(option => {
                    const entry = new Option(option.label, option.id);
                    entry.disabled = id === 'linux-video' && !option.id;
                    return entry;
                }));
                picker.dataset.options = listKey;
            }
            picker.value = selected;
        };
        updateList('linux-video', state.videoDevices, state.videoDevice);
        updateList('linux-mode', state.modes, state.mode);
        updateList('linux-audio', state.audioDevices, state.audioDevice);
        document.getElementById('meta-source').textContent =
            state.videoDevices.find(device => device.id === state.videoDevice)?.label || '—';
        const adaptiveSync = document.getElementById('linux-adaptive-sync');
        adaptiveSync.checked = state.adaptiveSyncHint;
        adaptiveSync.disabled = !state.adaptiveSyncHintAvailable;
        document.getElementById('linux-video-status').textContent = state.videoStatus;
        document.getElementById('audio-status').textContent = state.audioStatus;
        document.getElementById('linux-screenshot').disabled = !state.hasFrame;
    };

    document.addEventListener('DOMContentLoaded', () => {
        document.documentElement.dataset.side = 'right';
        const selectRow = (label, id, action) => {
            const row = document.createElement('div');
            row.className = 'row';
            const name = document.createElement('label');
            name.className = 'row-name';
            name.htmlFor = id;
            name.textContent = label;
            const picker = document.createElement('select');
            picker.className = 'language-select';
            picker.id = id;
            picker.style.maxWidth = '45vw';
            picker.addEventListener('change', () => post(action, picker.value));
            row.append(name, picker);
            return row;
        };
        const button = (label, id, action) => {
            const control = document.createElement('button');
            control.type = 'button';
            control.className = 'icon-btn';
            control.id = id;
            control.textContent = label;
            control.addEventListener('click', () => post(action));
            return control;
        };
        const video = document.getElementById('pane-video');
        const lowLatency = video.querySelector('[data-action="toggleLowLatency"]');
        lowLatency.title = 'Show the latest frame as soon as it arrives. Turn off to follow capture timestamps.';
        lowLatency.tabIndex = 0;
        lowLatency.addEventListener('keydown', event => {
            if (event.key === 'Enter' || event.key === ' ') {
                event.preventDefault();
                lowLatency.click();
            }
        });
        const hdr = video.querySelector('[data-action="toggleHDR"]');
        hdr.title = 'Experimental. Requests P010 HDR10 on a color-managed Wayland display.';
        hdr.tabIndex = 0;
        hdr.addEventListener('keydown', event => {
            if (event.key === 'Enter' || event.key === ' ') {
                event.preventDefault();
                hdr.click();
            }
        });
        const bar = document.createElement('div');
        bar.className = 'band';
        const heading = document.createElement('span');
        heading.className = 'band-title';
        heading.textContent = 'Capture';
        bar.append(heading, button('Refresh devices', 'linux-refresh', 'refreshDevices'));
        const videoStatus = document.createElement('p');
        videoStatus.className = 'audio-note';
        videoStatus.style.cssText = 'padding: 8px 16px; color: var(--ink2); overflow-wrap: anywhere';
        videoStatus.id = 'linux-video-status';
        videoStatus.setAttribute('role', 'status');
        const syncRow = document.createElement('label');
        syncRow.className = 'row';
        syncRow.title = 'Identify fullscreen capture as game content on supported Wayland compositors. The display settings control Adaptive Sync.';
        const syncName = document.createElement('span');
        syncName.className = 'row-name';
        syncName.textContent = 'Adaptive Sync hint';
        const sync = document.createElement('input');
        sync.type = 'checkbox';
        sync.id = 'linux-adaptive-sync';
        sync.addEventListener('change', () => post('setAdaptiveSyncHint', sync.checked));
        syncRow.append(syncName, sync);
        const actions = document.createElement('div');
        actions.className = 'row';
        actions.append(button('Save screenshot', 'linux-screenshot', 'screenshot'),
            button('Fullscreen', 'linux-fullscreen', 'fullscreen'));
        video.replaceChildren(bar, selectRow('Video device', 'linux-video', 'selectVideo'),
            selectRow('Capture mode', 'linux-mode', 'selectMode'), lowLatency, hdr, syncRow, actions, videoStatus);

        const audio = document.getElementById('pane-audio');
        const playback = audio.firstElementChild;
        playback.querySelector('.band-hint').removeAttribute('data-i18n');
        playback.querySelector('.band-hint').textContent = 'PulseAudio / PipeWire';
        const status = document.getElementById('audio-status');
        status.removeAttribute('data-i18n');
        status.setAttribute('role', 'status');
        const mute = audio.querySelector('[data-action="toggleMute"]');
        mute.tabIndex = 0;
        mute.addEventListener('keydown', event => {
            if (event.key === 'Enter' || event.key === ' ') {
                event.preventDefault();
                mute.click();
            }
        });
        audio.replaceChildren(playback, selectRow('Audio input', 'linux-audio', 'selectAudio'),
            mute,
            document.getElementById('slider-volume').closest('.row'), status.closest('.row'));

        const shortcuts = new Set(['shortcut.settings', 'shortcut.lowLatency',
            'shortcut.fullscreen', 'shortcut.screenshot', 'shortcut.hdr']);
        const shortcutsPane = document.getElementById('pane-shortcuts');
        for (const row of shortcutsPane.querySelectorAll('.row')) {
            if (!shortcuts.has(row.querySelector('.row-name')?.dataset.i18n)) row.remove();
        }
        for (const hint of shortcutsPane.querySelectorAll('.band-hint')) hint.remove();
        shortcutsPane.querySelector('.band:last-child')?.remove();
        const about = document.querySelector('[data-i18n="about.description"]');
        about.removeAttribute('data-i18n');
        about.textContent = 'Native Linux capture preview with GStreamer, GTK, and experimental Wayland HDR10.';
        document.querySelector('[data-i18n="about.renderer"]').nextElementSibling.textContent =
            'GTK · GStreamer · Wayland';
        const source = document.getElementById('source-trigger');
        source.dataset.multi = 'false';
        document.getElementById('source-popover').hidden = true;
        post('linuxReady');
    });
})();
