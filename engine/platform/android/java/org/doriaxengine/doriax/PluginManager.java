package org.doriaxengine.doriax;

import android.app.Activity;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.util.Log;

import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.TreeSet;
import java.util.concurrent.ConcurrentHashMap;

// Creates the plugins the manifest registers and runs the calls NativePlugin makes on them.
// A plugin is an application meta-data entry: org.doriaxengine.plugin.<Name> with its class.
public final class PluginManager {

	private static final String TAG = "Doriax";
	private static final String META_PREFIX = "org.doriaxengine.plugin.";

	// Not changed after the constructor: the engine thread reads it
	private final Map<String, Plugin> plugins = new LinkedHashMap<>();
	// The @PluginMethod methods of a plugin with a name, by "plugin.method"
	private final Map<String, Method[]> methods = new ConcurrentHashMap<>();

	PluginManager(Activity activity) {
		Bundle metaData = null;
		try {
			ApplicationInfo info = activity.getPackageManager()
					.getApplicationInfo(activity.getPackageName(), PackageManager.GET_META_DATA);
			metaData = info.metaData;
		} catch (PackageManager.NameNotFoundException e) {
			Log.e(TAG, "Could not read the plugins of the manifest", e);
		}
		if (metaData == null) {
			return;
		}

		// Sorted, so every device creates them in the same order
		for (String key : new TreeSet<>(metaData.keySet())) {
			if (!key.startsWith(META_PREFIX)) {
				continue;
			}
			String name = key.substring(META_PREFIX.length());
			String className = metaData.getString(key);
			try {
				Plugin plugin = (Plugin) Class.forName(className).getConstructor().newInstance();
				plugin.attach(activity, name);
				plugins.put(name, plugin);
			} catch (ReflectiveOperationException | LinkageError | ClassCastException | NullPointerException e) {
				Log.e(TAG, "Plugin " + name + " could not be created from " + className, e);
			}
		}
	}

	// Called from native code, on the engine thread

	public String[] getNames() {
		return plugins.keySet().toArray(new String[0]);
	}

	// Null for a method that returns nothing, is missing or threw
	public Object call(String name, String method, Object[] args) {
		Plugin plugin = plugins.get(name);
		if (plugin == null) {
			return null;
		}

		Method target = findMethod(plugin, name, method, args);
		if (target == null) {
			Log.e(TAG, "Plugin " + name + " has no @PluginMethod " + method + " taking " + describe(args));
			return null;
		}

		try {
			Object result = target.invoke(plugin, convert(args, target.getParameterTypes()));
			if (result == null || result instanceof Boolean || result instanceof Number || result instanceof String) {
				return result;
			}
			if (result instanceof CharSequence || result instanceof Character) {
				return result.toString();
			}
			Log.w(TAG, "Plugin " + name + "." + method + " returned a " + result.getClass().getName()
					+ ", which the game can't take");
		} catch (InvocationTargetException e) {
			Log.e(TAG, "Plugin " + name + "." + method + " failed", e.getCause());
		} catch (IllegalAccessException | RuntimeException e) {
			Log.e(TAG, "Plugin " + name + "." + method + " could not be called", e);
		}
		return null;
	}

	private Method findMethod(Plugin plugin, String name, String method, Object[] args) {
		String key = name + "." + method;
		Method[] candidates = methods.get(key);
		if (candidates == null) {
			List<Method> found = new ArrayList<>();
			for (Method candidate : plugin.getClass().getMethods()) {
				if (candidate.getName().equals(method) && candidate.isAnnotationPresent(PluginMethod.class)) {
					found.add(candidate);
				}
			}
			// getMethods() has no order: ties go one way everywhere
			found.sort(Comparator.comparing(Method::toString));
			candidates = found.toArray(new Method[0]);
			methods.put(key, candidates);
		}

		Method best = null;
		int bestScore = -1;
		for (Method candidate : candidates) {
			int score = match(candidate.getParameterTypes(), args);
			if (score > bestScore) {
				best = candidate;
				bestScore = score;
			}
		}
		return best;
	}

	// -1 when the method can't take the values, more for the closer of two overloads
	private static int match(Class<?>[] types, Object[] args) {
		if (types.length != args.length) {
			return -1;
		}

		int score = 0;
		for (int i = 0; i < types.length; i++) {
			Class<?> type = types[i];
			Object arg = args[i];
			if (arg == null) {
				if (type.isPrimitive()) return -1;
			} else if (arg instanceof Boolean) {
				if (type == boolean.class || type == Boolean.class) score += 2;
				else if (type.isInstance(arg)) score += 1;
				else return -1;
			} else if (arg instanceof Number) {
				if (isDecimal(type)) {
					score += (arg instanceof Double) ? 2 : 1;
				} else if (isInteger(type)) {
					// a Double loses its fraction, so it fits least
					score += (arg instanceof Long) ? 2 : 0;
				} else if (type.isInstance(arg)) {
					score += 1;
				} else {
					return -1;
				}
			} else if (type.isInstance(arg)) {
				score += (type == arg.getClass()) ? 2 : 1;
			} else {
				return -1;
			}
		}
		return score;
	}

	private static boolean isInteger(Class<?> type) {
		return type == int.class || type == Integer.class || type == long.class || type == Long.class
				|| type == short.class || type == Short.class || type == byte.class || type == Byte.class;
	}

	private static boolean isDecimal(Class<?> type) {
		return type == float.class || type == Float.class || type == double.class || type == Double.class;
	}

	// The engine sends every number as a Long or a Double
	private static Object[] convert(Object[] args, Class<?>[] types) {
		Object[] converted = new Object[args.length];
		for (int i = 0; i < args.length; i++) {
			Object arg = args[i];
			Class<?> type = types[i];
			if (arg instanceof Number) {
				Number number = (Number) arg;
				if (type == int.class || type == Integer.class) arg = number.intValue();
				else if (type == long.class || type == Long.class) arg = number.longValue();
				else if (type == float.class || type == Float.class) arg = number.floatValue();
				else if (type == double.class || type == Double.class) arg = number.doubleValue();
				else if (type == short.class || type == Short.class) arg = number.shortValue();
				else if (type == byte.class || type == Byte.class) arg = number.byteValue();
			}
			converted[i] = arg;
		}
		return converted;
	}

	private static String describe(Object[] args) {
		if (args.length == 0) {
			return "no arguments";
		}
		StringBuilder text = new StringBuilder("(");
		for (int i = 0; i < args.length; i++) {
			if (i > 0) text.append(", ");
			Object arg = args[i];
			if (arg == null) text.append("nil");
			else if (arg instanceof Boolean) text.append("boolean");
			else if (arg instanceof Long) text.append("integer");
			else if (arg instanceof Number) text.append("number");
			else text.append("string");
		}
		return text.append(")").toString();
	}

	// Called by MainActivity, on the UI thread

	void onCreate() {
		for (Plugin plugin : plugins.values()) plugin.onCreate();
	}

	void onStart() {
		for (Plugin plugin : plugins.values()) plugin.onStart();
	}

	void onResume() {
		for (Plugin plugin : plugins.values()) plugin.onResume();
	}

	void onPause() {
		for (Plugin plugin : plugins.values()) plugin.onPause();
	}

	void onStop() {
		for (Plugin plugin : plugins.values()) plugin.onStop();
	}

	void onDestroy() {
		for (Plugin plugin : plugins.values()) plugin.onDestroy();
	}

	void onActivityResult(int requestCode, int resultCode, Intent data) {
		for (Plugin plugin : plugins.values()) plugin.onActivityResult(requestCode, resultCode, data);
	}

	void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
		for (Plugin plugin : plugins.values()) plugin.onRequestPermissionsResult(requestCode, permissions, grantResults);
	}

	void onNewIntent(Intent intent) {
		for (Plugin plugin : plugins.values()) plugin.onNewIntent(intent);
	}
}
