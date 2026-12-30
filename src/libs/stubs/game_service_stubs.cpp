// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "game_service_stubs.h"
#include "../../logging/log.h"
#include <string>

namespace Layra::Libs::Stubs {

using namespace HLE;

static int Unsupported(CpuContext& ctx) {
    return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
}

// ---- NpTrophy2 ----
static int NpTrophy2GetGameInfo(CpuContext& ctx) { return Unsupported(ctx); }

// ---- CES ----
static int CesUcsProfileInitSJis1997Cp932(CpuContext& ctx) { return Unsupported(ctx); }
static int CesMbcsUcsContextInit(CpuContext& ctx) { return Unsupported(ctx); }

// ---- NpUniversalDataSystem ----
static int NpUniversalDataSystemTerminate(CpuContext& ctx) { return Unsupported(ctx); }
static int NpGameIntentTerminate(CpuContext& ctx) { return Unsupported(ctx); }

// ---- WebBrowserDialog ----
static int WebBrowserDialogInitialize(CpuContext& ctx) { return Unsupported(ctx); }
static int WebBrowserDialogTerminate(CpuContext& ctx) { return Unsupported(ctx); }

// ---- Streaming / Share ----
static int GameLiveStreamingInitialize(CpuContext& ctx) { return Unsupported(ctx); }
static int SharePlayInitialize(CpuContext& ctx) { return Unsupported(ctx); }
static int ShareTerminate(CpuContext& ctx) { return Unsupported(ctx); }
static int ShareFeaturePermit(CpuContext& ctx) { return Unsupported(ctx); }
// KytyPS5 and SharpEmu return OK for this screenshot-overlay setter.
static int ShareSetScreenshotOverlayImage(CpuContext& ctx) {
    return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_OK);
}

// ---- Voice ----
static int VoiceInit(CpuContext& ctx) { return Unsupported(ctx); }
static int VoiceSetThreadsParams(CpuContext& ctx) { return Unsupported(ctx); }
static int VoiceCreatePort(CpuContext& ctx) { return Unsupported(ctx); }
static int VoiceDeletePort(CpuContext& ctx) { return Unsupported(ctx); }
static int VoiceConnectIPortToOPort(CpuContext& ctx) { return Unsupported(ctx); }
static int VoiceDisconnectIPortFromOPort(CpuContext& ctx) { return Unsupported(ctx); }
static int VoiceEnd(CpuContext& ctx) { return Unsupported(ctx); }

// ---- Content ----
static int ContentSearchInit(CpuContext& ctx) { return Unsupported(ctx); }
static int ContentDeleteInitialize(CpuContext& ctx) { return Unsupported(ctx); }
static int VideoRecordingSetInfo(CpuContext& ctx) { return Unsupported(ctx); }

#define REG_EXP(nid, name, lib, gen, func) manager.RegisterExport({nid, name, lib, gen, func})

void GameServiceStubs::RegisterExports(ModuleManager& manager) {
    LOG_INFO("STUBS", "Registering game service stubs...");

    REG_EXP("4IzqhhUQ3nk", "sceNpTrophy2GetGameInfo", "libSceNpTrophy2", Generation::Gen4 | Generation::Gen5, NpTrophy2GetGameInfo);
    
    REG_EXP("ZiDCxUUGbec", "sceCesUcsProfileInitSJis1997Cp932", "libSceLibcInternal", Generation::Gen4 | Generation::Gen5, CesUcsProfileInitSJis1997Cp932);
    REG_EXP("538bRGc6Zo8", "sceCesMbcsUcsContextInit", "libSceLibcInternal", Generation::Gen4 | Generation::Gen5, CesMbcsUcsContextInit);
    
    REG_EXP("47UAEuQl+iI", "sceNpUniversalDataSystemTerminate", "libSceNpUniversalDataSystem", Generation::Gen5, NpUniversalDataSystemTerminate);
    REG_EXP("0HBYxYAjmf0", "sceNpGameIntentTerminate", "libSceNpGameIntent", Generation::Gen5, NpGameIntentTerminate);
    
    REG_EXP("jqb7HntFQFc", "sceWebBrowserDialogInitialize", "libSceWebBrowserDialog", Generation::Gen5, WebBrowserDialogInitialize);
    REG_EXP("ocHtyBwHfys", "sceWebBrowserDialogTerminate", "libSceWebBrowserDialog", Generation::Gen5, WebBrowserDialogTerminate);
    
    REG_EXP("kvYEw2lBndk", "sceGameLiveStreamingInitialize", "libSceGameLiveStreaming", Generation::Gen5, GameLiveStreamingInitialize);
    REG_EXP("isruqthpYcw", "sceSharePlayInitialize", "libSceSharePlay", Generation::Gen5, SharePlayInitialize);
    REG_EXP("0IL1keINExQ", "sceShareTerminate", "libSceShareUtility", Generation::Gen5, ShareTerminate);
    REG_EXP("YBiIdcDPrxs", "sceShareFeaturePermit", "libSceShareUtility", Generation::Gen5, ShareFeaturePermit);
    REG_EXP("T64o-315wbg", "sceShareSetScreenshotOverlayImage", "libSceShareUtility", Generation::Gen5, ShareSetScreenshotOverlayImage);
    
    REG_EXP("9TrhuGzberQ", "sceVoiceInit", "libSceVoice", Generation::Gen5, VoiceInit);
    REG_EXP("clyKUyi3RYU", "sceVoiceSetThreadsParams", "libSceVoice", Generation::Gen5, VoiceSetThreadsParams);
    REG_EXP("nXpje5yNpaE", "sceVoiceCreatePort", "libSceVoice", Generation::Gen5, VoiceCreatePort);
    REG_EXP("b7kJI+nx2hg", "sceVoiceDeletePort", "libSceVoice", Generation::Gen5, VoiceDeletePort);
    REG_EXP("oV9GAdJ23Gw", "sceVoiceConnectIPortToOPort", "libSceVoice", Generation::Gen5, VoiceConnectIPortToOPort);
    REG_EXP("ajVj3QG2um4", "sceVoiceDisconnectIPortFromOPort", "libSceVoice", Generation::Gen5, VoiceDisconnectIPortFromOPort);
    REG_EXP("Oo0S5PH7FIQ", "sceVoiceEnd", "libSceVoice", Generation::Gen5, VoiceEnd);
    
    REG_EXP("dPj4ZtRcIWk", "sceContentSearchInit", "libSceContentSearch", Generation::Gen5, ContentSearchInit);
    REG_EXP("zoxb0wEChEM", "sceContentDeleteInitialize", "libSceContentDelete", Generation::Gen5, ContentDeleteInitialize);
    
    REG_EXP("Fc8qxlKINYQ", "sceVideoRecordingSetInfo", "libSceVideoRecording", Generation::Gen5, VideoRecordingSetInfo);
    
}

} // namespace Layra::Libs::Stubs
