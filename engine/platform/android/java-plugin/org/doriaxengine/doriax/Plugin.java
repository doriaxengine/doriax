package org.doriaxengine.doriax;

import android.app.Activity;
import android.content.Intent;

// Base of an Android plugin. The activity creates one instance of each plugin class,
// with its constructor without arguments, before the engine starts.
public abstract class Plugin {

	private Activity activity;
	private String name;

	// Called by PluginManager
	final void attach(Activity activity, String name) {
		this.activity = activity;
		this.name = name;
	}

	public final Activity getActivity() {
		return activity;
	}

	// The name NativePlugin calls it by
	public final String getName() {
		return name;
	}

	// Activity lifecycle, on the UI thread. onCreate runs before the engine starts.
	public void onCreate() {}
	public void onStart() {}
	public void onResume() {}
	public void onPause() {}
	public void onStop() {}
	public void onDestroy() {}

	public void onActivityResult(int requestCode, int resultCode, Intent data) {}
	public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {}
	public void onNewIntent(Intent intent) {}

	// Sends an event to NativePlugin.onEvent, from any thread. The game gets it at the start
	// of a frame. Values are booleans, numbers and strings; anything else goes as its text.
	protected final void emit(String event, Object... values) {
		Object[] sent = new Object[values == null ? 0 : values.length];
		for (int i = 0; i < sent.length; i++) {
			Object value = values[i];
			if (value == null || value instanceof Boolean || value instanceof Number || value instanceof String) {
				sent[i] = value;
			} else {
				sent[i] = String.valueOf(value);
			}
		}
		nativeEmit(name, event, sent);
	}

	private static native void nativeEmit(String plugin, String event, Object[] values);
}
