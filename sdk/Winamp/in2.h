#ifndef NULLSOFT_WINAMP_IN2H
#define NULLSOFT_WINAMP_IN2H
// Input plugin interface

#include "out.h"
#ifdef __cplusplus
class api_service;
#endif

// If you want your input plugin to support unicode then define the following which will then
// adjust required functions to their unicode variants. This is supported from Winamp 5.3+.
#define IN_UNICODE   0x0F000000
#define IN_INIT_RET  0xF0000000

#ifdef UNICODE_INPUT_PLUGIN
#define in_char wchar_t
#define IN_VER_OLD (IN_UNICODE | 0x100)
#ifdef _WIN64
#define IN_VER (IN_UNICODE | 0x102)
#else
#define IN_VER (IN_UNICODE | 0x101)
#endif
#define IN_VER_RET (IN_INIT_RET | IN_VER)
#else
#define in_char char
#define IN_VER_OLD 0x100
#ifdef _WIN64
#define IN_VER 0x102
#else
#define IN_VER 0x101
#endif
#define IN_VER_RET (IN_INIT_RET | IN_VER)
#endif

// added 5.64+ & updated 5.66+
//
// specify IN_VER if you want to provide a unicode (wchar_t*) description and only work on 5.64+
// specify IN_VER_OLD to use the original (char*) description as before
// note: we are using the fact that sizeof(char*) == sizeof(wchar_t*) to be able to allow this
//       so now when using IN_VER you will need to cast description to (wchar_t*) to set this.

// added 5.66+
// specify IN_VER_RET to allow for the init(..) member to return an int status value as either
// IN_INIT_SUCCESS or IN_INIT_FAILURE to allow for better support with loading failures or if
// needing to specifically prevent loading if required e.g. OS incompatibility or access issues.
//
// Also added is the 'service' member which saves sending a IPC_GET_API_SERVICE call on loading
// which will be filled in if IN_VER_RET is specified in the 'version' member of the plug-in.

#define IN_MODULE_FLAG_USES_OUTPUT_PLUGIN 1

// By default Winamp assumes your input plugin wants to use Winamp's EQ, and doesn't do replay gain
// if you handle any of these yourself (EQ, Replay Gain adjustments), then set these flags accordingly

// Set this if you want to implement your own EQ inplace of using Winamp's native implementation.
#define IN_MODULE_FLAG_EQ 2

// Set this if you adjusted volume for replay gain. For tracks with no replay gain metadata then you
// should clear this flag UNLESS you handle "non_replaygain" gain adjustment yourself then keep it.
#define IN_MODULE_FLAG_REPLAYGAIN 8 

// Use this if you queried for the replay gain preamp parameter and used it. This is new to 5.54 clients.
#define IN_MODULE_FLAG_REPLAYGAIN_PREAMP 16
#ifdef _WIN64
// WACUP x64 In_Module::wacup_flags bitmask (verified by disassembling WACUP x64 Winamp.dll
// and native x64 in_*.dll modules):
#define IN_MODULE_WACUP_FLAG_EXTENDED_CALLBACK      0x00000001u // Has extra callback pointer at +0x108
#define IN_MODULE_WACUP_FLAG_GET_EXTENDED_FILE_INFO 0x00000002u // Exports winampGetExtendedFileInfoW (required by ML/metadata!)
#define IN_MODULE_WACUP_FLAG_SET_EXTENDED_FILE_INFO 0x00000004u // Exports winampSetExtendedFileInfoW + winampWriteExtendedFileInfo
#define IN_MODULE_WACUP_FLAG_UNIFIED_FILE_INFO      0x00000008u // Exports winampUseUnifiedFileInfoDlg / winampAddUnifiedFileInfoPane
#define IN_MODULE_WACUP_FLAG_EXTENDED_READ          0x00000020u // Exports winampGetExtendedRead_openW (+ getData/setTime/close)
#define IN_MODULE_WACUP_FLAG_EXTENDED_READ_FLOAT    0x00000080u // Exports winampGetExtendedRead_openW_float
#define IN_MODULE_WACUP_FLAG_VIDEO                  0x00000200u // Plug-in can play video streams

// WACUP x64 uses a streamlined 64-bit In_Module ABI (verified against Winamp.dll & in_flac.dll x64):
// - Pause and UnPause are merged into a single callback: void (*Pause)(int paused) at +0x70
// - Legacy vis callbacks (SAGetMode, SAAdd, VSAAddPCMData, VSAGetMode, VSAAdd, VSASetInfo)
//   and EQSet are removed; outMod is at +0xE0 and service is at +0xE8.
typedef struct
{
  int version;              // +0x00: module type (IN_VER / IN_VER_RET)
  unsigned int wacup_flags; // +0x04: WACUP x64 capability flags (IN_MODULE_WACUP_FLAG_*)
  char *description;        // +0x08: description of module (wchar_t* when (version & 0xFFFFFF) > 0x100)

  HWND hMainWindow;         // +0x10: Winamp/WACUP main window (filled in by host)
  HINSTANCE hDllInstance;   // +0x18: DLL instance handle (filled in by host)

  char *FileExtensions;     // +0x20: UTF-16LE wchar_t* (cast to char*) on WACUP x64: L"ext\0Description (*.EXT)\0"

  int is_seekable;          // +0x28: is this stream seekable?
  int UsesOutputPlug;       // +0x2C: IN_MODULE_FLAG_* flags

  void (__cdecl *Config)(HWND hwndParent); // +0x30
  void (__cdecl *About)(HWND hwndParent);  // +0x38

  int (__cdecl *Init)();                   // +0x40
  void (__cdecl *Quit)();                  // +0x48

  #define GETFILEINFO_TITLE_LENGTH 2048
  void (__cdecl *GetFileInfo)(const in_char *file, in_char *title, int *length_in_ms); // +0x50

  #define INFOBOX_EDITED 0
  #define INFOBOX_UNCHANGED 1
  int (__cdecl *InfoBox)(const in_char *file, HWND hwndParent); // +0x58

  int (__cdecl *IsOurFile)(const in_char *fn); // +0x60

  int (__cdecl *Play)(const in_char *fn);      // +0x68
  void (__cdecl *Pause)(int paused);           // +0x70: 1 = pause, 0 = unpause
  int (__cdecl *IsPaused)();                   // +0x78
  void (__cdecl *Stop)();                      // +0x80

  int (__cdecl *GetLength)();                  // +0x88
  int (__cdecl *GetOutputTime)();              // +0x90
  void (__cdecl *SetOutputTime)(int time_in_ms); // +0x98

  void (__cdecl *SetVolume)(int volume);       // +0xA0
  void (__cdecl *SetPan)(int pan);             // +0xA8

  void (__cdecl *SAVSAInit)(int maxlatency_in_ms, int srate); // +0xB0
  void (__cdecl *SAVSADeInit)();                              // +0xB8
  void (__cdecl *SAAddPCMData)(void *PCMData, int nch, int bps, int timestamp); // +0xC0

  int (__cdecl *dsp_isactive)(); // +0xC8
  int (__cdecl *dsp_dosamples)(short int *samples, int numsamples, int bps, int nch, int srate); // +0xD0

  void (__cdecl *SetInfo)(int bitrate, int srate, int stereo, int synched); // +0xD8

  Out_Module *outMod; // +0xE0: filled in by host

  #ifdef __cplusplus
  api_service *service; // +0xE8: filled in by host
  #else
  void *service;
  #endif

  void (__cdecl *PreUpdateExts)(); // +0xF0: optional 0-arg callback called by WACUP if non-NULL
  void *wacup_reserved1;           // +0xF8: filled in by WACUP
  void *wacup_reserved2;           // +0x100: filled in by WACUP
  void *wacup_reserved3;           // +0x108: optional extended callback when wacup_flags & 1
  void *wacup_reserved_pad[4];     // +0x110..+0x12F: safety padding (total 0x130 bytes)
} In_Module;

#if defined(__cplusplus) && (__cplusplus >= 201103L)
#include <stddef.h>
static_assert(offsetof(In_Module, description) == 0x08, "x64 In_Module::description offset");
static_assert(offsetof(In_Module, FileExtensions) == 0x20, "x64 In_Module::FileExtensions offset");
static_assert(offsetof(In_Module, Play) == 0x68, "x64 In_Module::Play offset");
static_assert(offsetof(In_Module, Pause) == 0x70, "x64 In_Module::Pause offset");
static_assert(offsetof(In_Module, IsPaused) == 0x78, "x64 In_Module::IsPaused offset");
static_assert(offsetof(In_Module, Stop) == 0x80, "x64 In_Module::Stop offset");
static_assert(offsetof(In_Module, SetVolume) == 0xA0, "x64 In_Module::SetVolume offset");
static_assert(offsetof(In_Module, SAVSAInit) == 0xB0, "x64 In_Module::SAVSAInit offset");
static_assert(offsetof(In_Module, dsp_isactive) == 0xC8, "x64 In_Module::dsp_isactive offset");
static_assert(offsetof(In_Module, SetInfo) == 0xD8, "x64 In_Module::SetInfo offset");
static_assert(offsetof(In_Module, outMod) == 0xE0, "x64 In_Module::outMod offset");
static_assert(offsetof(In_Module, service) == 0xE8, "x64 In_Module::service offset");
static_assert(offsetof(In_Module, PreUpdateExts) == 0xF0, "x64 In_Module::PreUpdateExts offset");
static_assert(sizeof(In_Module) == 0x130, "x64 In_Module size");
#endif

#else
typedef struct 
{
  int version;              // module type (IN_VER)
  char *description;        // description of module, with version string

  HWND hMainWindow;         // Winamp's main window (filled in by Winamp - is a valid HWND on 5.1+ clients)
  HINSTANCE hDllInstance;   // DLL instance handle (Also filled in by Winamp)

  char *FileExtensions;     // "mp3\0Layer 3 MPEG\0mp2\0Layer 2 MPEG\0mpg\0Layer 1 MPEG\0"
                            // May be altered from Config, so the user can select what they want
	
  int is_seekable;          // is this stream seekable? 
  int UsesOutputPlug;       // does this plug-in use the output plug-ins? (musn't ever change, ever :)
                            // note that this has turned into a "flags" field see IN_MODULE_FLAG_*

  void (__cdecl *Config)(HWND hwndParent); // configuration dialog
  void (__cdecl *About)(HWND hwndParent);  // about dialog

  // 5.66 - changed from void (__cdecl *Init)(); if using IN_VER_RET or IN_VER_RET_OLD
  int (__cdecl *Init)();				// called at program init
  void (__cdecl *Quit)();				// called at program quit

  #define GETFILEINFO_TITLE_LENGTH 2048 
  // If file == NULL then the currently playing file is used (assumes you've cached it as required)
  void (*GetFileInfo)(const in_char *file, in_char *title, int *length_in_ms);

  #define INFOBOX_EDITED 0
  #define INFOBOX_UNCHANGED 1
  int (__cdecl *InfoBox)(const in_char *file, HWND hwndParent);

  int (__cdecl *IsOurFile)(const in_char *fn);    // called before extension checks, to allow detection of mms://, etc

  // playback stuff
  int (__cdecl *Play)(const in_char *fn);  // return zero on success, -1 on file-not-found, some other value on other (stopping Winamp) error
  void (__cdecl *Pause)();                 // pause stream
  void (__cdecl *UnPause)();               // unpause stream
  int (__cdecl *IsPaused)();               // ispaused? return 1 if paused, 0 if not
  void (__cdecl *Stop)();                  // stop (unload) stream

  // time stuff
  int (__cdecl *GetLength)();              // get length in ms
  int (__cdecl *GetOutputTime)();          // returns current output time in ms. (usually returns outMod->GetOutputTime()
  void (__cdecl *SetOutputTime)(int time_in_ms);  // seeks to point in stream (in ms). Usually you signal your thread to seek, which seeks and calls outMod->Flush()..

  // volume stuff
  void (__cdecl *SetVolume)(int volume);   // from 0 to 255.. usually just call outMod->SetVolume
  void (__cdecl *SetPan)(int pan);         // from -127 to 127.. usually just call outMod->SetPan
	
  // in-window builtin vis stuff
  void (__cdecl *SAVSAInit)(int maxlatency_in_ms, int srate);  // call once in Play(). maxlatency_in_ms should be the value returned from outMod->Open()
  // call after opening audio device with max latency in ms and samplerate
  void (__cdecl *SAVSADeInit)();           // call in Stop()

  // simple vis supplying mode
  void (__cdecl *SAAddPCMData)(void *PCMData, int nch, int bps, int timestamp);    // sets the spec data directly from PCM data quick and easy way
                                   // to get vis working :)  needs at least 576 samples :)

  // advanced vis supplying mode, only use if you're cool. Use SAAddPCMData for most stuff.
  int (__cdecl *SAGetMode)();       // gets csa (the current type (4=ws,2=osc,1=spec))  use when calling SAAdd()
  int (__cdecl *SAAdd)(void *data, int timestamp, int csa);    // sets the spec data, filled in by Winamp

  // vis stuff (plug-in)
  // simple vis supplying mode
  void (__cdecl *VSAAddPCMData)(void *PCMData, int nch, int bps, int timestamp);   // sets the vis data directly from PCM data  quick and easy way
                                   // to get vis working :)  needs at least 576 samples :)

  // advanced vis supplying mode, only use if you're cool. Use VSAAddPCMData for most stuff.
  int (__cdecl *VSAGetMode)(int *specNch, int *waveNch);       // use to figure out what to give to VSAAdd
  int (__cdecl *VSAAdd)(void *data, int timestamp);            // filled in by Winamp, called by plug-in

  // call this in Play() to tell the vis plug-ins the current output params. 
  void (__cdecl *VSASetInfo)(int srate, int nch); // <-- Correct (benski, dec 2005).. old declaration had the params backwards

  // dsp plug-in processing: 
  // (filled in by Winamp, calld by input plug)

  // returns 1 if active (which means that the number of samples returned by dsp_dosamples could be
  // greater than went in.. Use it to estimate if you'll have enough room in the output buffer
  int (__cdecl *dsp_isactive)();

  // returns number of samples to output. This can be as much as twice numsamples. 
  // be sure to allocate enough buffer for samples, then.
  int (__cdecl *dsp_dosamples)(short int *samples, int numsamples, int bps, int nch, int srate);

  // eq stuff
  void (__cdecl *EQSet)(int on, char data[10], int preamp); // 0-64 each, 31 is +0, 0 is +12, 63 is -12. Do nothing to ignore.

  // info setting (filled in by Winamp)
  void (__cdecl *SetInfo)(int bitrate, int srate, int stereo, int synched); // if -1, changes ignored? :)

  Out_Module *outMod; // filled in by Winamp, optionally used :)

  // filled in by Winamp (added 5.66+ to replace need to call IPC_GET_API_SERVICE on loading)
  #ifdef __cplusplus
  api_service *service;
  #else
  void * service;
  #endif
} In_Module;
#endif

// added 5.66+
// return values from the init(..) which determines if Winamp will continue loading
// and handling the plugin or if it will disregard the load attempt. If GEN_INIT_FAILURE
// is returned then the plugin will be listed as [NOT LOADED] on the plug-in prefs page.
#define IN_INIT_SUCCESS 0
#define IN_INIT_FAILURE 1


// These are the return values to be used with the uninstall plugin export function:
// __declspec(dllexport) int __cdecl winampUninstallPlugin(HINSTANCE hDllInst, HWND hwndDlg, int param)
// which determines if Winamp can uninstall the plugin immediately or on Winamp restart.
// If this is not exported then Winamp will assume an uninstall with reboot is the only way.
//
#define IN_PLUGIN_UNINSTALL_NOW    0x1
#define IN_PLUGIN_UNINSTALL_REBOOT 0x0
//
// Uninstall support was added from 5.0+ and uninstall now support from 5.5+ though note
// that it is down to you to ensure that if uninstall now is returned that it will not
// cause a crash i.e. don't use if you've been subclassing the main window.
//
// The HWND passed in the calling of winampUninstallPlugin(..) is the preference page HWND.
//

// For a input plugin to be correctly detected by Winamp you need to ensure that
// the exported winampGetInModule2(..) is exported as an undecorated function
// e.g.
// #ifdef __cplusplus
//   extern "C" {
// #endif
// __declspec(dllexport) In_Module * __cdecl winampGetInModule2(){ return &plugin; }
// #ifdef __cplusplus
//   }
// #endif
//

#endif