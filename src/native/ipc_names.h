// Kernel object names shared by the chain DLL, the modes DLL and the loader
// (src/loader/IpcNames.cs must match).
#pragma once
#define AML_IPC_PREFIX L"Local\\AppleMusicLabs."
#define AML_IPC_RATE_MUTE AML_IPC_PREFIX L"RateMute"              // modes DLL raises it around a rate change
#define AML_IPC_CHAIN_READY_FMT AML_IPC_PREFIX L"ChainReady.%lu"   // + Apple Music process id
#define AML_IPC_CHAIN_FAILED_FMT AML_IPC_PREFIX L"ChainFailed.%lu"
