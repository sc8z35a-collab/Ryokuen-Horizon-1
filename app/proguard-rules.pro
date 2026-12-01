# Keep JNI entry points on MainActivity while stripping debug logs in Release builds
-keep class com.ryokuen.horizon.MainActivity {
    native <methods>;
}

-assumenosideeffects class android.util.Log {
    public static int v(...);
    public static int d(...);
    public static int i(...);
}
