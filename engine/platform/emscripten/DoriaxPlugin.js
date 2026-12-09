// Base of a web plugin; exports put it before the plugins' scripts
var DoriaxPlugin = class {
    // Its name is set by now
    onCreate() {}
    // The page was hidden or shown again
    onPause() {}
    onResume() {}

    // To NativePlugin.onEvent; values other than booleans,
    // numbers and strings go as JSON
    emit(event, ...values) {
        DoriaxPlugin.send(this.name, String(event), values);
    }

    static register(name, PluginClass) {
        const plugin = new PluginClass();
        plugin.name = name;
        DoriaxPlugin.plugins[name] = plugin;
        try {
            plugin.onCreate();
        } catch (e) {
            console.error('Plugin ' + name + '.onCreate failed:', e);
        }
    }

    static plain(value) {
        if (value === undefined || value === null) return null;
        const type = typeof value;
        if (type === 'boolean' || type === 'string') return value;
        if (type === 'number') return isFinite(value) ? value : null;
        if (type === 'bigint') return Number(value);
        try {
            return JSON.stringify(value);
        } catch (e) {
            return String(value);
        }
    }

    // Events wait for the engine, which starts after the plugins
    static send(name, event, values) {
        const json = JSON.stringify(values.map(DoriaxPlugin.plain));
        if (!DoriaxPlugin.started) {
            DoriaxPlugin.pending.push([name, event, json]);
            return;
        }
        DoriaxPlugin.deliver(name, event, json);
    }

    static deliver(name, event, json) {
        // allocated here, freed by the engine
        const pointers = [name, event, json].map(function(text) {
            const size = lengthBytesUTF8(text) + 1;
            const buffer = _malloc(size);
            stringToUTF8(text, buffer, size);
            return buffer;
        });
        ccall('doriax_plugin_event', null, ['number', 'number', 'number'], pointers);
    }

    // Called by the engine when it runs
    static start() {
        DoriaxPlugin.started = true;
        const pending = DoriaxPlugin.pending;
        DoriaxPlugin.pending = [];
        for (const entry of pending) {
            DoriaxPlugin.deliver(entry[0], entry[1], entry[2]);
        }
    }

    // Called by the engine when the game pauses or resumes
    static setPaused(paused) {
        for (const name of Object.keys(DoriaxPlugin.plugins)) {
            const plugin = DoriaxPlugin.plugins[name];
            try {
                if (paused) plugin.onPause();
                else plugin.onResume();
            } catch (e) {
                console.error('Plugin ' + name + (paused ? '.onPause' : '.onResume') + ' failed:', e);
            }
        }
    }
};
// no prototype, so any name can be a plugin's
DoriaxPlugin.plugins = Object.create(null);
DoriaxPlugin.pending = [];
DoriaxPlugin.started = false;
