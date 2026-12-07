# Add project specific ProGuard rules here.
# By default, the flags in this file are appended to flags specified
# in /Users/eduardolima/Library/Android/sdk/tools/proguard/proguard-android.txt
# You can edit the include path and order by changing the proguardFiles
# directive in build.gradle.
#
# For more details, see
#   http://developer.android.com/guide/developing/tools/proguard.html

# Add any project specific keep options here:

# If your project uses WebView with JS, uncomment the following
# and specify the fully qualified class name to the JavaScript interface
# class:
#-keepclassmembers class fqcn.of.javascript.interface.for.webview {
#   public *;
#}

-keep class org.doriaxengine.doriax.* {*;}

# Plugins are created from their manifest entry and called by method name
-keepattributes RuntimeVisibleAnnotations
-keep class * extends org.doriaxengine.doriax.Plugin {
    <init>();
    @org.doriaxengine.doriax.PluginMethod <methods>;
}

# WorkManager, used by Google Mobile Ads, creates its database by reflection
-keep class * extends androidx.room.RoomDatabase { <init>(); }
