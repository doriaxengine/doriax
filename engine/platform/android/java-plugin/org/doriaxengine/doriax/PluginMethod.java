package org.doriaxengine.doriax;

import java.lang.annotation.ElementType;
import java.lang.annotation.Retention;
import java.lang.annotation.RetentionPolicy;
import java.lang.annotation.Target;

// Marks a public method of a Plugin that NativePlugin.call can reach. It runs on the engine
// thread, takes booleans, numbers and strings, and returns one of them or nothing.
@Retention(RetentionPolicy.RUNTIME)
@Target(ElementType.METHOD)
public @interface PluginMethod {
}
