#include <falso_jni/FalsoJNI.h>
#include <falso_jni/FalsoJNI_Impl.h>
#include <falso_jni/FalsoJNI_Logger.h>

/*
 * JNI Methods
*/

/* Steam Link activity / SDL methods (implemented in sl/sl_video.c). */
extern jobject sl_jni_getContext(jmethodID id, va_list args);
extern void sl_jni_showVideoSurface(jmethodID id, va_list args);
extern void sl_jni_hideVideoSurface(jmethodID id, va_list args);
extern void sl_jni_setVideoDisplayRect(jmethodID id, va_list args);
extern void sl_jni_void_nop(jmethodID id, va_list args);
extern jobject sl_jni_null_object(jmethodID id, va_list args);
extern jboolean sl_jni_false(jmethodID id, va_list args);

NameToMethodID nameToMethodId[] = {
		{ 101, "getContext", METHOD_TYPE_OBJECT },
		{ 102, "showVideoSurface", METHOD_TYPE_VOID },
		{ 103, "hideVideoSurface", METHOD_TYPE_VOID },
		{ 104, "setVideoDisplayRect", METHOD_TYPE_VOID },
		{ 105, "createVideoTexture", METHOD_TYPE_OBJECT },
		{ 106, "updateVideoTexture", METHOD_TYPE_VOID },
		{ 107, "releaseVideoTexture", METHOD_TYPE_VOID },
		{ 108, "findBestDecoder", METHOD_TYPE_OBJECT },
		{ 109, "shouldEnableLowLatencyOptions", METHOD_TYPE_BOOLEAN },
};

MethodsBoolean methodsBoolean[] = {
		{ 109, sl_jni_false },
};
MethodsByte methodsByte[] = {};
MethodsChar methodsChar[] = {};
MethodsDouble methodsDouble[] = {};
MethodsFloat methodsFloat[] = {};
MethodsInt methodsInt[] = {};
MethodsLong methodsLong[] = {};
MethodsObject methodsObject[] = {
		{ 101, sl_jni_getContext },
		{ 105, sl_jni_null_object },
		{ 108, sl_jni_null_object },
};
MethodsShort methodsShort[] = {};
MethodsVoid methodsVoid[] = {
		{ 102, sl_jni_showVideoSurface },
		{ 103, sl_jni_hideVideoSurface },
		{ 104, sl_jni_setVideoDisplayRect },
		{ 106, sl_jni_void_nop },
		{ 107, sl_jni_void_nop },
};

/*
 * JNI Fields
*/

// System-wide constant that applications sometimes request
// https://developer.android.com/reference/android/content/Context.html#WINDOW_SERVICE
char WINDOW_SERVICE[] = "window";

// System-wide constant that's often used to determine Android version
// https://developer.android.com/reference/android/os/Build.VERSION.html#SDK_INT
// Possible values: https://developer.android.com/reference/android/os/Build.VERSION_CODES
const int SDK_INT = 19; // Android 4.4 / KitKat

NameToFieldID nameToFieldId[] = {
		{ 0, "WINDOW_SERVICE", FIELD_TYPE_OBJECT }, 
		{ 1, "SDK_INT", FIELD_TYPE_INT },
};

FieldsBoolean fieldsBoolean[] = {};
FieldsByte fieldsByte[] = {};
FieldsChar fieldsChar[] = {};
FieldsDouble fieldsDouble[] = {};
FieldsFloat fieldsFloat[] = {};
FieldsInt fieldsInt[] = {
		{ 1, SDK_INT },
};
FieldsObject fieldsObject[] = {
		{ 0, WINDOW_SERVICE },
};
FieldsLong fieldsLong[] = {};
FieldsShort fieldsShort[] = {};

__FALSOJNI_IMPL_CONTAINER_SIZES
