#pragma once
#include "cabbird/sdk/services/unity_metadata.h"
#include "cabbird/sdk/services/il2cpp.h"
#define CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID "cabbird.unity.method-hook"
#define CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_VERSION 1u
#define CABBIRD_UNITY_METHOD_HOOK_V1_INTERPRETED 1u
#ifdef __cplusplus
extern "C" {
#endif

typedef struct CabbirdUnityMethodHookRequestV1 {
    uint32_t struct_size;
    CabbirdUnityMethodRequestV1 method;
    void* detour;
    /* Published before the first callback can run. Must outlive the hook. */
    uintptr_t* passthrough;
    CabbirdStringViewV1 label;
    /* Optional named native ABI evidence in the active host Unity Profile. */
    CabbirdStringViewV1 abi_evidence;
} CabbirdUnityMethodHookRequestV1;

typedef struct CabbirdUnityMethodHookInfoV1 {
    uint32_t struct_size;
    uint32_t flags;
    uintptr_t original;
    CabbirdGenerationHandleV1 handle;
} CabbirdUnityMethodHookInfoV1;

/* create/refresh require the observed Game domain. The host validates the exact
 * method shape and Profile instruction evidence. Interpreted methods change only
 * their own verified dispatch aliases; a shared interpreter body is never hooked.
 * Each detour must acquire a callback lease, including passthrough invocations.
 * A failed lease acquisition must immediately call original and return.
 * release disables the source before draining leases. After scope stop starts,
 * leases fail and callbacks may only call original. Native methods may omit an
 * unused MethodInfo argument; interpreted callbacks must match the exact opaque
 * MethodInfo identity they resolved inside with_runtime.
 * ABI evidence failure or dispatch ownership change returns UNAVAILABLE. */
typedef struct CabbirdUnityMethodHookServiceV1 {
    uint32_t struct_size;
    uint32_t service_version;
    void* user;
    CabbirdStatusV1 (CABBIRD_CALL *create)(void*, const CabbirdUnityMethodHookRequestV1*, CabbirdUnityMethodHookInfoV1*);
    CabbirdStatusV1 (CABBIRD_CALL *refresh)(void*, CabbirdGenerationHandleV1);
    CabbirdStatusV1 (CABBIRD_CALL *release)(void*, CabbirdGenerationHandleV1);
    CabbirdStatusV1 (CABBIRD_CALL *begin_callback)(void*, CabbirdGenerationHandleV1, CabbirdGenerationHandleV1*);
    CabbirdStatusV1 (CABBIRD_CALL *end_callback)(void*, CabbirdGenerationHandleV1);
    /* Borrow V2 only during a live callback lease on the observed Game thread.
     * Background detours receive PERMISSION_DENIED and must pass through. */
    CabbirdStatusV1 (CABBIRD_CALL *with_runtime)(void*, CabbirdGenerationHandleV1 callback_lease,
        CabbirdIl2CppCallbackV2, void* callback_user);
} CabbirdUnityMethodHookServiceV1;
#ifdef __cplusplus
}
#endif
