/*
 * metahook_plugin.cpp - MetaHookSv loader adapter for vkskeleton.
 *
 * Binary interface (Windows x86):
 *   CreateInterface("METAHOOK_PLUGIN_API_VERSION004") -> IPluginsV4*
 *
 * The vtable of IPluginsV4 comes from IBaseInterface (virtual destructor in
 * slot 0), followed by Init, Shutdown, LoadEngine, LoadClient, ExitGame and
 * GetVersion.  We declare that layout locally so this DLL builds without a
 * checkout of the MetaHookSv SDK; the strings and slot order are the ABI.
 *
 * The API/export structs below contain only the leading fields we use; the
 * padding counts are the indices of the upstream metahook_api_t /
 * cl_exportfuncs_t fields and must be kept in sync with MetaHookSv.
 *
 * The renderer itself is plain C in vkskeleton.c.  On Linux that file is a
 * constructor-bearing .so hooked through dlsym/GLX; on Windows the same core
 * is linked into this DLL and driven through the callbacks below.
 */

#include <string.h>

extern "C" {
void vkskeleton_win_init(void);
int vkskeleton_win_install_hooks(void *engine, void *client, void *engine_blob,
                                 void *client_blob, void *iat, void *blob_iat);
void vkskeleton_win_client_export(void **slot, const char *name);
void vkskeleton_win_log(const char *msg);
}

/* All MetaHook interfaces are MSVC classes: __thiscall member functions. */
#define MH_THISCALL __attribute__((thiscall))

/* MetaHook's ICommandLine (include/Interface/ICommandLine.h), first five
 * slots in MSVC vtable order; no virtual destructor.  Declared outside the
 * anonymous namespace on purpose: with internal linkage and no implementation
 * in this file, GCC treats calls through it as unreachable (it emitted
 * "call 0" for CheckParm). */
class MhCommandLine {
public:
    virtual void MH_THISCALL CreateCmdLine(const char *commandline) = 0;
    virtual const char *MH_THISCALL GetCmdLine(void) const = 0;
    virtual const char *MH_THISCALL CheckParm(const char *psz,
                                              const char **value) const = 0;
    virtual void MH_THISCALL RemoveParm(const char *parm) = 0;
    virtual void MH_THISCALL AppendParm(const char *parm,
                                        const char *values) = 0;
};

namespace {

/* MetaHook is built with MSVC.  There IBaseInterface's virtual destructor is
 * ONE vtable slot (the scalar deleting destructor, __thiscall(unsigned)),
 * whereas GCC/MinGW (Itanium ABI) emits TWO slots for a virtual destructor.
 * Declaring "virtual ~VkPluginsV4()" therefore shifted every method by one:
 * MetaHook's Init() call landed in our deleting destructor, which freed a
 * static object and left 12 bytes of arguments on the stack.  So no virtual
 * destructor here: slot 0 is an explicit stand-in with the MSVC signature,
 * and all methods are __thiscall like MSVC member functions. */

class VkPluginsV4 {
public:
    virtual void *MH_THISCALL ScalarDeletingDestructor(unsigned int flags);
    virtual void MH_THISCALL Init(void *api, void *iface, void *save);
    virtual void MH_THISCALL Shutdown(void);
    virtual void MH_THISCALL LoadEngine(void *engfuncs);
    virtual void MH_THISCALL LoadClient(void *exportfuncs);
    virtual void MH_THISCALL ExitGame(int result);
    virtual const char *MH_THISCALL GetVersion(void);
};

/* Leading part of mh_interface_t. */
struct InterfacePrefix {
    MhCommandLine *CommandLine;
};

/* Leading part of metahook_api_t (METAHOOK_API_VERSION 115). */
struct ApiPrefix {
    void *UnHook;             /* 0 */
    void *InlineHook;         /* 1 */
    void *VFTHook;            /* 2 */
    void *IATHook;            /* 3 */
    void *pad0[3];            /* 4..6: GetClassFuncAddr, GetModuleBase,
                                 GetModuleSize */
    void *GetEngineModule;    /* 7 */
    void *pad1[21];           /* 8..28 */
    void *GetClientModule;    /* 29 */
    void *pad2[12];           /* 30..41 */
    void *GetBlobEngineModule;/* 42 */
    void *GetBlobClientModule;/* 43 */
    void *pad3[11];           /* 44..54 */
    void *BlobIATHook;        /* 55 */
};

/* cl_exportfuncs_t (MetaHook include/cdll_export.h): one function pointer
 * per client.dll export, in this order. */
const char *const client_export_names[] = {
    "Initialize", "HUD_Init", "HUD_VidInit", "HUD_Redraw",
    "HUD_UpdateClientData", "HUD_Reset", "HUD_PlayerMove",
    "HUD_PlayerMoveInit", "HUD_PlayerMoveTexture", "IN_ActivateMouse",
    "IN_DeactivateMouse", "IN_MouseEvent", "IN_ClearStates", "IN_Accumulate",
    "CL_CreateMove", "CL_IsThirdPerson", "CL_CameraOffset", "KB_Find",
    "CAM_Think", "V_CalcRefdef", "HUD_AddEntity", "HUD_CreateEntities",
    "HUD_DrawNormalTriangles", "HUD_DrawTransparentTriangles",
    "HUD_StudioEvent", "HUD_PostRunCmd", "HUD_Shutdown",
    "HUD_TxferLocalOverrides", "HUD_ProcessPlayerState",
    "HUD_TxferPredictionData", "Demo_ReadBuffer", "HUD_ConnectionlessPacket",
    "HUD_GetHullBounds", "HUD_Frame", "HUD_Key_Event", "HUD_TempEntUpdate",
    "HUD_GetUserEntity", "HUD_VoiceStatus", "HUD_DirectorMessage",
    "HUD_GetStudioModelInterface", "HUD_ChatInputPosition",
    "HUD_GetPlayerTeam", "ClientFactory",
};

typedef void *(*GetModuleFn)(void);

VkPluginsV4 g_plugin;
void *g_api;

void *MH_THISCALL VkPluginsV4::ScalarDeletingDestructor(unsigned int)
{
    return this; /* static singleton: never freed */
}

void MH_THISCALL VkPluginsV4::Init(void *api, void *iface, void *)
{
    InterfacePrefix *mh = (InterfacePrefix *)iface;

    g_api = api;
    vkskeleton_win_init();
    /* The Windows engine renders into offscreen framebuffer objects and
     * stretches the result to the window; vkskeleton only renders draws
     * aimed at the default framebuffer, so that left the screen black.
     * -nofbo makes the engine draw to the window directly.  Init runs
     * before the engine parses its command line and sets up video. */
    if (mh && mh->CommandLine && !mh->CommandLine->CheckParm("-nofbo", NULL)) {
        mh->CommandLine->AppendParm("-nofbo", NULL);
        vkskeleton_win_log("vkskeleton: added -nofbo to the engine command line\n");
    }
}

void MH_THISCALL VkPluginsV4::Shutdown(void)
{
}

void MH_THISCALL VkPluginsV4::LoadEngine(void *)
{
    ApiPrefix *api = (ApiPrefix *)g_api;
    if (!api)
        return;

    void *engine = api->GetEngineModule
                       ? ((GetModuleFn)api->GetEngineModule)()
                       : NULL;
    void *blob = api->GetBlobEngineModule
                     ? ((GetModuleFn)api->GetBlobEngineModule)()
                     : NULL;
    vkskeleton_win_install_hooks(engine, NULL, blob, NULL, api->IATHook,
                                 api->BlobIATHook);
}

void MH_THISCALL VkPluginsV4::LoadClient(void *exportfuncs)
{
    ApiPrefix *api = (ApiPrefix *)g_api;
    if (!api)
        return;

    void *client = api->GetClientModule
                       ? ((GetModuleFn)api->GetClientModule)()
                       : NULL;
    void *blob = api->GetBlobClientModule
                     ? ((GetModuleFn)api->GetBlobClientModule)()
                     : NULL;
    vkskeleton_win_install_hooks(NULL, client, NULL, blob, api->IATHook,
                                 api->BlobIATHook);

    void **slots = (void **)exportfuncs;
    if (slots) {
        for (unsigned i = 0;
             i < sizeof(client_export_names) / sizeof(client_export_names[0]); i++)
            vkskeleton_win_client_export(&slots[i], client_export_names[i]);
    }
}

void MH_THISCALL VkPluginsV4::ExitGame(int)
{
}

const char *MH_THISCALL VkPluginsV4::GetVersion(void)
{
    return "vkskeleton-vulkan 0.2 (MetaHookSv)";
}

} // namespace

extern "C" __declspec(dllexport) void *CreateInterface(const char *name,
                                                       int *returnCode)
{
    if (name && !strcmp(name, "METAHOOK_PLUGIN_API_VERSION004")) {
        if (returnCode)
            *returnCode = 0; /* IFACE_OK */
        return &g_plugin;
    }
    if (returnCode)
        *returnCode = 1; /* IFACE_FAILED */
    return NULL;
}
