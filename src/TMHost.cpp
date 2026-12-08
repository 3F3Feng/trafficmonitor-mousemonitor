// TMHost - minimal TrafficMonitor-style host used to verify the plugin ABI
// and the data sources outside of TrafficMonitor itself.
#include "PluginInterface.h"
#include <windows.h>
#include <stdio.h>

typedef ITMPlugin* (*PFN_GetInstance)();

int main(int argc, char** argv)
{
    const wchar_t* dllPath = L"D:\\Documents\\TrafficMonitor\\plugins\\MouseMonitor.dll";
    if (argc > 1) {
        static wchar_t buf[MAX_PATH];
        MultiByteToWideChar(CP_ACP, 0, argv[1], -1, buf, MAX_PATH);
        dllPath = buf;
    }
    HMODULE h = LoadLibraryW(dllPath);
    if (!h) {
        printf("LoadLibrary failed: %lu\n", GetLastError());
        return 1;
    }
    PFN_GetInstance getInst = (PFN_GetInstance)GetProcAddress(h, "TMPluginGetInstance");
    if (!getInst) {
        printf("GetProcAddress(TMPluginGetInstance) failed: %lu\n", GetLastError());
        return 2;
    }
    ITMPlugin* p = getInst();
    if (!p) { printf("factory returned null\n"); return 3; }

    printf("APIVersion=%d\n", p->GetAPIVersion());
    for (int i = 0; i < ITMPlugin::TMI_MAX; i++) {
        const wchar_t* s = p->GetInfo((ITMPlugin::PluginInfoIndex)i);
        printf("info[%d]=%ls\n", i, s ? s : L"(null)");
    }
    for (int i = 0; i < 3; i++) {
        IPluginItem* it = p->GetItem(i);
        if (!it) { printf("item[%d]=null\n", i); continue; }
        printf("item[%d] name=%ls id=%ls label=%ls value=%ls sample=%ls custom=%d\n", i,
               it->GetItemName(), it->GetItemId(), it->GetItemLableText(), it->GetItemValueText(),
               it->GetItemValueSampleText(), it->IsCustomDraw() ? 1 : 0);
    }

    for (int tick = 0; tick < 10; tick++) {
        p->DataRequired();
        Sleep(1000);
        IPluginItem* b = p->GetItem(0);
        IPluginItem* d = p->GetItem(1);
        printf("[%02d] battery=%ls dpi=%ls tooltip=%ls\n", tick, b->GetItemValueText(),
               d->GetItemValueText(), p->GetTooltipInfo());
        fflush(stdout);
    }
    printf("done\n");
    return 0;
}
