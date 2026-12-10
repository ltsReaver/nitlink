(() => {
    // Adapt the WebView2 messages used by the shared settings menu to WebKitGTK.
    const messages = new EventTarget();
    const pickers = new Map();
    const post = (action, value) => window.webkit.messageHandlers.nitlink.postMessage({ action, value });
    window.chrome = { webview: {
        postMessage: payload => post(payload.action, payload.value),
        addEventListener: (...args) => messages.addEventListener(...args)
    } };

    window.nitlinkReceive = data => {
        messages.dispatchEvent(new MessageEvent('message', { data }));
        const state = data.state;
        if (!state || !pickers.size) return;

        pickers.get('linux-video')(state.videoDevices, state.videoDevice);
        pickers.get('linux-mode')(state.modes, state.mode);
        pickers.get('linux-audio')(state.audioDevices, state.audioDevice);
        const languages = [...document.getElementById('language-select').options];
        pickers.get('linux-language')(languages.map(option => ({
            id: option.value, label: option.textContent
        })), state.languagePreference);
        const sleep = document.querySelector('[data-action="togglePreventSleep"]');
        if (state.preventSleep && !state.sleepInhibited)
            sleep.title = 'The desktop did not grant a sleep inhibitor.';
        const availability = (action, enabled, title) => {
            const row = document.querySelector('[data-action="' + action + '"]');
            row.setAttribute('aria-disabled', String(!enabled));
            row.tabIndex = enabled ? 0 : -1;
            row.title = title;
        };
        availability('cyclePresentPacing', state.pacingAvailable, state.pacingAvailable
            ? 'Choose when NitLink requests a repaint. Changed frames skips identical SDR pictures.'
            : 'Presentation pacing is available for SDR capture.');
        availability('toggleVSync', state.vsyncAvailable, state.vsyncAvailable
            ? 'When off, ask the Wayland compositor to allow tearing. The compositor decides when to honor it.'
            : 'This display session does not expose Wayland tearing control.');
        document.getElementById('pacing-val').textContent = {
            latest: 'Latest frame', captured: 'Capture rate', unique: 'Changed frames'
        }[state.presentPacing];
        const ms = us => us >= 0 ? (us / 1000).toFixed(1) + ' ms' : 'unavailable';
        document.getElementById('audio-health').textContent = [
            state.audioStatus,
            'Requested capture buffer: ' + state.audioFifoMs + ' ms',
            'Effective capture buffer: ' + ms(state.pulseCaptureBufferUs),
            'Effective capture period: ' + ms(state.pulseCapturePeriodUs),
            'Requested playback buffer: ' + state.audioRenderMs + ' ms',
            'Pipeline minimum latency: ' + ms(state.pulsePipelineLatencyUs),
        ].join('\n');
        const pip = document.getElementById('linux-pip');
        pip.disabled = !state.pipAvailable;
        pip.textContent = state.pipOpen ? 'Close picture-in-picture' : 'Open picture-in-picture';
        pip.setAttribute('aria-pressed', String(state.pipOpen));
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
            const picker = document.createElement('button');
            picker.type = 'button';
            picker.className = 'language-select linux-picker';
            picker.id = id;
            const value = document.createElement('span');
            value.textContent = '—';
            value.id = id + '-value';
            name.id = id + '-label';
            picker.setAttribute('aria-labelledby', name.id + ' ' + value.id);
            picker.append(value);
            const list = document.createElement('div');
            list.id = id + '-options';
            list.className = 'linux-picker-options';
            list.setAttribute('popover', 'auto');
            list.setAttribute('role', 'group');
            list.setAttribute('aria-labelledby', name.id);
            picker.setAttribute('popovertarget', list.id);
            list.addEventListener('beforetoggle', event => {
                if (event.newState !== 'open') return;
                const bounds = picker.getBoundingClientRect();
                const below = window.innerHeight - bounds.bottom;
                const above = bounds.top;
                const openBelow = below >= Math.min(220, above);
                list.style.right = (window.innerWidth - bounds.right) + 'px';
                list.style.maxHeight = (Math.min(240, openBelow ? below : above) - 4) + 'px';
                list.style.top = openBelow ? bounds.bottom + 'px' : 'auto';
                list.style.bottom = openBelow ? 'auto' : (window.innerHeight - bounds.top) + 'px';
            });
            list.addEventListener('toggle', event => {
                if (event.newState !== 'open') return;
                const option = list.querySelector('[aria-pressed="true"]:enabled') ||
                    list.querySelector('button:enabled');
                option?.focus();
            });
            list.addEventListener('keydown', event => {
                const step = { ArrowUp: -1, ArrowDown: 1 }[event.key];
                if (!step) return;
                const options = [...list.querySelectorAll('button:enabled')];
                const index = options.indexOf(document.activeElement);
                options[Math.max(0, Math.min(options.length - 1, index + step))]?.focus();
                event.preventDefault();
            });
            let listKey;
            pickers.set(id, (options, selected) => {
                const key = JSON.stringify([options, selected]);
                if (key === listKey) return;
                listKey = key;
                value.textContent = options.find(option => option.id === selected)?.label || '—';
                list.replaceChildren(...options.map(option => {
                    const entry = document.createElement('button');
                    entry.type = 'button';
                    entry.textContent = option.label;
                    entry.disabled = id === 'linux-video' && !option.id;
                    entry.setAttribute('aria-pressed', String(option.id === selected));
                    entry.addEventListener('click', () => {
                        list.hidePopover();
                        picker.focus();
                        if (option.id !== selected) post(action, option.id);
                    });
                    return entry;
                }));
            });
            row.append(name, picker, list);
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
        const setting = action => {
            const row = video.querySelector('[data-action="' + action + '"]');
            row.tabIndex = 0;
            row.addEventListener('click', event => {
                if (row.getAttribute('aria-disabled') === 'true')
                    event.stopPropagation();
            });
            row.addEventListener('keydown', event => {
                if (event.target === row && (event.key === 'Enter' || event.key === ' ')) {
                    event.preventDefault();
                    row.click();
                }
            });
            return row;
        };
        const lowLatency = setting('toggleLowLatency');
        lowLatency.title = 'Show the latest frame as soon as it arrives. Turn off to follow capture timestamps.';
        const hdr = setting('toggleHDR');
        hdr.title = 'Experimental. Requests P010 HDR10 on a color-managed Wayland display.';
        const cursor = setting('toggleHidePcCursor');
        const vsync = setting('toggleVSync');
        const pacing = setting('cyclePresentPacing');
        const sleep = setting('togglePreventSleep');
        const aspect = setting('cycleAspect');
        const panel = setting('cyclePanelSide');
        const languageSource = document.getElementById('language-select').closest('.row');
        languageSource.style.display = 'none';
        const language = selectRow('Language', 'linux-language', 'setLanguage');
        language.querySelector('label').dataset.i18n = 'language.label';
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
        const pip = video.querySelector('#slider-pip-opacity').closest('.settings-group');
        const noSignal = video.querySelector('#no-signal-section-band').closest('.settings-group');
        for (const action of ['cycleNoSignalMode', 'chooseNoSignalImage', 'cycleNoSignalFit', 'cycleNoSignalDimImage'])
            setting(action);
        const hint = noSignal.querySelector('.band-hint');
        hint.removeAttribute('data-i18n');
        hint.textContent = 'When no capture frame is available';
        const pipActions = document.createElement('div');
        pipActions.className = 'row';
        pipActions.append(button('Open picture-in-picture', 'linux-pip', 'togglePiP'));
        pip.append(pipActions);
        video.replaceChildren(bar, selectRow('Video device', 'linux-video', 'selectVideo'),
            selectRow('Capture mode', 'linux-mode', 'selectMode'), lowLatency, vsync, pacing, hdr, syncRow,
            cursor, sleep, aspect, noSignal, pip, panel, language, languageSource, actions, videoStatus);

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
        const buffer = (id, label, help) => {
            const input = document.getElementById(id);
            input.min = '20';
            const row = input.closest('.row');
            const name = row.querySelector('label');
            name.removeAttribute('data-i18n');
            name.textContent = label;
            row.title = help;
            row.querySelector('.audio-help').remove();
            return row;
        };
        const drift = document.getElementById('audio-drift');
        const driftRow = drift.closest('.row');
        driftRow.querySelector('.audio-help').remove();
        driftRow.title = 'Let PulseAudio adjust capture timestamps against the playback clock when needed.';
        const debug = document.getElementById('audio-debug');
        const debugRow = debug.closest('.row');
        debugRow.querySelector('.audio-help').remove();
        debug.addEventListener('change', () => post('audioDiagnostics', debug.checked));
        document.getElementById('audio-refresh').addEventListener('click', () => post('audioDiagnosticsRefresh'));
        const diagnostics = document.getElementById('audio-diagnostics');
        audio.replaceChildren(playback, selectRow('Audio input', 'linux-audio', 'selectAudio'),
            mute,
            document.getElementById('slider-volume').closest('.row'),
            buffer('audio-fifo', 'Capture buffer', 'Requested input buffer. Changing it briefly restarts audio.'),
            buffer('audio-render', 'Playback buffer', 'Requested output buffer. Changing it briefly restarts audio.'),
            driftRow, debugRow, status.closest('.row'), diagnostics);

        const shortcuts = new Set(['shortcut.settings', 'shortcut.lowLatency',
            'shortcut.fullscreen', 'shortcut.screenshot', 'shortcut.hdr', 'shortcut.aspectRatio',
            'shortcut.pictureInPicture']);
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
