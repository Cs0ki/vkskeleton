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
}

namespace {

class VkPluginsV4 {
public:
    virtual ~VkPluginsV4() {}
    virtual void Init(void *api, void *iface, void *save);
    virtual void Shutdown(void);
    virtual void LoadEngine(void *engfuncs);
    virtual void LoadClient(void *exportfuncs);
    virtual void ExitGame(int result);
    virtual const char *GetVersion(void);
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

/* Leading part of cl_exportfuncs_t. */
struct ExportPrefix {
    void *pad0[14];           /* 0..13 */
    void *CL_CreateMove;      /* 14 */
    void *pad1[4];            /* 15..18 */
    void *V_CalcRefdef;       /* 19 */
    void *pad2[19];           /* 20..38 */
    void *HUD_GetStudioModelInterface; /* 39 */
};

typedef void *(*GetModuleFn)(void);

VkPluginsV4 g_plugin;
void *g_api;

void VkPluginsV4::Init(void *api, void *, void *)
{
    g_api = api;
    vkskeleton_win_init();
}

void VkPluginsV4::Shutdown(void)
{
}

void VkPluginsV4::LoadEngine(void *)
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

void VkPluginsV4::LoadClient(void *exportfuncs)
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

    ExportPrefix *exports = (ExportPrefix *)exportfuncs;
    if (exports) {
        vkskeleton_win_client_export(&exports->CL_CreateMove, "CL_CreateMove");
        vkskeleton_win_client_export(&exports->V_CalcRefdef, "V_CalcRefdef");
        vkskeleton_win_client_export(&exports->HUD_GetStudioModelInterface,
                                     "HUD_GetStudioModelInterface");
    }
}

void VkPluginsV4::ExitGame(int)
{
}

const char *VkPluginsV4::GetVersion(void)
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
