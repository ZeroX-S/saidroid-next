#include <jni.h>
#include <gio/gio.h>
#include <stdlib.h>

static char **jstring_array_to_strv(JNIEnv *env, jobjectArray array, jsize *out_len) {
    if (!array) return NULL;
    jsize len = (*env)->GetArrayLength(env, array);
    if (len < 0 || len > 64) return NULL;
    char **strv = (char **)g_malloc0((size_t)(len + 1) * sizeof(char *));
    for (jsize i = 0; i < len; i++) {
        jstring item = (jstring)(*env)->GetObjectArrayElement(env, array, i);
        if (!item) {
            (*env)->DeleteLocalRef(env, item);
            g_strfreev(strv);
            return NULL;
        }
        const char *utf = (*env)->GetStringUTFChars(env, item, NULL);
        if (!utf) {
            (*env)->DeleteLocalRef(env, item);
            g_strfreev(strv);
            return NULL;
        }
        strv[i] = g_strdup(utf);
        (*env)->ReleaseStringUTFChars(env, item, utf);
        (*env)->DeleteLocalRef(env, item);
    }
    if (out_len) *out_len = len;
    return strv;
}

static gboolean call_set_permissions(JNIEnv *env, jstring package, jobjectArray keys, jobjectArray values) {
    if (!package || !keys || !values) return FALSE;
    jsize klen = 0, vlen = 0;
    char **kstrv = jstring_array_to_strv(env, keys, &klen);
    if (!kstrv) return FALSE;
    char **vstrv = jstring_array_to_strv(env, values, &vlen);
    if (!vstrv || klen != vlen) {
        g_strfreev(kstrv);
        if (vstrv) g_strfreev(vstrv);
        return FALSE;
    }
    const char *app = (*env)->GetStringUTFChars(env, package, NULL);
    if (!app) {
        g_strfreev(kstrv);
        g_strfreev(vstrv);
        return FALSE;
    }
    GError *error = NULL;
    GDBusConnection *connection = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    GVariant *reply = connection ? g_dbus_connection_call_sync(
        connection, "org.saildroid.Permissions", "/org/saildroid/Permissions",
        "org.saildroid.Permissions", "SetPermissions",
        g_variant_new("(s^as^as)", app, (const char *const *)kstrv, (const char *const *)vstrv),
        G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &error) : NULL;
    gboolean ok = FALSE;
    if (reply) {
        g_variant_get(reply, "(b)", &ok);
        g_variant_unref(reply);
    }
    if (connection) g_object_unref(connection);
    g_clear_error(&error);
    (*env)->ReleaseStringUTFChars(env, package, app);
    g_strfreev(kstrv);
    g_strfreev(vstrv);
    return ok;
}

JNIEXPORT jboolean JNICALL Java_SdPermissionController_nativeDecision(
        JNIEnv *env, jclass type, jstring package, jstring permission) {
    (void)type;
    if (!package || !permission) return JNI_FALSE;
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

JNIEXPORT jint JNICALL Java_SdPermissionController_nativePromptBatch(
        JNIEnv *env, jclass type, jstring package, jobjectArray permissions) {
    (void)type;
    if (!package || !permissions) return -1;
    jsize len = 0;
    char **pstrv = jstring_array_to_strv(env, permissions, &len);
    if (!pstrv || len == 0) {
        if (pstrv) g_strfreev(pstrv);
        return -1;
    }
    const char *app = (*env)->GetStringUTFChars(env, package, NULL);
    if (!app) {
        g_strfreev(pstrv);
        return -1;
    }
    GError *error = NULL;
    GDBusConnection *connection = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    GVariant *reply = connection ? g_dbus_connection_call_sync(
        connection, "org.saildroid.Permissions", "/org/saildroid/Permissions",
        "org.saildroid.Permissions", "PromptBatch",
        g_variant_new("(s^as)", app, (const char *const *)pstrv),
        G_VARIANT_TYPE("(i)"), G_DBUS_CALL_FLAGS_NONE, 75000, NULL, &error) : NULL;
    gint32 status = -1;
    if (reply) {
        g_variant_get(reply, "(i)", &status);
        g_variant_unref(reply);
    }
    if (connection) g_object_unref(connection);
    g_clear_error(&error);
    (*env)->ReleaseStringUTFChars(env, package, app);
    g_strfreev(pstrv);
    return (jint)status;
}

JNIEXPORT jboolean JNICALL Java_SdPermissionController_nativeSetPermissions(
        JNIEnv *env, jclass type, jstring package, jobjectArray keys, jobjectArray values) {
    (void)type;
    return call_set_permissions(env, package, keys, values) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_org_saildroid_manager_AppPermissionManager_nativeSetPermissions(
        JNIEnv *env, jclass type, jstring package, jobjectArray keys, jobjectArray values) {
    (void)type;
    return call_set_permissions(env, package, keys, values) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_org_saildroid_manager_AppPermissionManager_nativeClearPermissions(
        JNIEnv *env, jclass type, jstring package) {
    (void)type;
    if (!package) return JNI_FALSE;
    const char *app = (*env)->GetStringUTFChars(env, package, NULL);
    if (!app) return JNI_FALSE;
    GError *error = NULL;
    GDBusConnection *connection = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    GVariant *reply = connection ? g_dbus_connection_call_sync(
        connection, "org.saildroid.Permissions", "/org/saildroid/Permissions",
        "org.saildroid.Permissions", "ClearPermissions",
        g_variant_new("(s)", app),
        G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &error) : NULL;
    gboolean ok = FALSE;
    if (reply) {
        g_variant_get(reply, "(b)", &ok);
        g_variant_unref(reply);
    }
    if (connection) g_object_unref(connection);
    g_clear_error(&error);
    (*env)->ReleaseStringUTFChars(env, package, app);
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_org_saildroid_manager_AppPermissionManager_nativeBrokerActive(
        JNIEnv *env, jclass type) {
    (void)env;
    (void)type;
    GError *error = NULL;
    GDBusConnection *connection = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    if (!connection) {
        g_clear_error(&error);
        return JNI_FALSE;
    }
    GVariant *reply = g_dbus_connection_call_sync(
        connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "NameHasOwner",
        g_variant_new("(s)", "org.saildroid.Permissions"),
        G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 1500, NULL, &error);
    gboolean owned = FALSE;
    if (reply) {
        g_variant_get(reply, "(b)", &owned);
        g_variant_unref(reply);
    }
    g_object_unref(connection);
    g_clear_error(&error);
    return owned ? JNI_TRUE : JNI_FALSE;
}
