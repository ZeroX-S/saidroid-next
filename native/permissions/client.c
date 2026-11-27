#include <jni.h>
#include <gio/gio.h>

JNIEXPORT jboolean JNICALL Java_SdPermissionController_nativeDecision(
        JNIEnv *env, jclass type, jstring package, jstring permission) {
    (void)type;
    const char *app = (*env)->GetStringUTFChars(env, package, NULL);
    if (!app) return JNI_FALSE;
    const char *name = (*env)->GetStringUTFChars(env, permission, NULL);
    if (!name) {
        (*env)->ReleaseStringUTFChars(env, package, app);
        return JNI_FALSE;
    }
    GError *error = NULL;
    GDBusConnection *connection = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    GVariant *reply = connection ? g_dbus_connection_call_sync(
        connection, "org.saildroid.Permissions", "/org/saildroid/Permissions",
        "org.saildroid.Permissions", "Request", g_variant_new("(ss)", app, name),
        G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 70000, NULL, &error) : NULL;
    gboolean allowed = FALSE;
    if (reply) {
        g_variant_get(reply, "(b)", &allowed);
        g_variant_unref(reply);
    }
    if (connection) g_object_unref(connection);
    g_clear_error(&error);
    (*env)->ReleaseStringUTFChars(env, permission, name);
    (*env)->ReleaseStringUTFChars(env, package, app);
    return allowed ? JNI_TRUE : JNI_FALSE;
}
