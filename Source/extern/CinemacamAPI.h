// CinemacamAPI.h: lets another SKSE plugin borrow the camera from Cinemacam.
//
// SPDX-License-Identifier: MIT
// This file only is MIT licensed, so any mod can copy it in whatever its own
// licence. Cinemacam itself is GPL-3.0-or-later.
//
// What it is for: your mod runs a camera of its own for a while (a tactical
// camera, a flying camera, a photo mode, a scripted scene). Borrow the camera
// when yours starts and give it back when it ends. While any mod holds it,
// Cinemacam changes nothing about the camera: its camera position, shoulder
// and zoom, FOV, collision smoothing, noise, hit and casting kicks, cinematic
// mode, dialogue and menu cameras, view switch glide and Fade To Black are all
// off, and the zoom buttons and view switch go straight to Skyrim. You get the
// camera exactly as Skyrim alone would have it.
//
// Using it, at SKSE's kPostLoad message or any time after:
//
//   #include "CinemacamAPI.h"
//   auto cinemacam = Cinemacam::API::Get();          // empty if Cinemacam isn't installed
//   if (cinemacam) cinemacam.RequestCamera("My Mod"); // your camera starts
//   ...
//   if (cinemacam) cinemacam.ReleaseCamera("My Mod"); // your camera ends
//
// - The name is yours to pick (use your mod's name); it shows in Cinemacam's
//   log so players can see who holds the camera. Up to 64 bytes of UTF-8.
// - Asking twice under the same name holds the camera once, and one
//   ReleaseCamera ends it. Several mods can hold it at once; Cinemacam takes
//   it back when the last one gives it back.
// - Safe to call from any thread. The camera changes hands on Cinemacam's next
//   camera frame, so in practice the frame after you ask. Anything Cinemacam
//   would have done while you hold the camera (a spell, arrow or hit kick, the
//   cinematic hotkey) is dropped, never played once you give it back.
// - Knowing when you can move the camera: IsCameraYours("My Mod") is true only
//   when called from inside Skyrim's camera update (your own hook on a camera
//   state's update, for example), on a frame where Cinemacam has already let
//   go of the camera, and while you hold it. From then until that update ends
//   Cinemacam won't touch the camera, even if you give it back partway through.
//   Everywhere else it is false: another thread, an SKSE task, a menu, while
//   loading, and the frame you asked in if Cinemacam was already busy with it.
//   Ask again each frame; don't keep an earlier answer. Optional: older
//   Cinemacam versions don't have it (IsCameraYours is then null).
// - Borrowing lasts until you give the camera back, also across loading a
//   save. Give it back when your camera ends, or Cinemacam stays off.
// - Cinemacam gives way at once rather than gliding, since your camera decides
//   how it starts, and takes the camera back at once when you give it back.
//
// The functions are plain C exports of Cinemacam.dll, so you can also look
// them up yourself with GetProcAddress:
//   int  Cinemacam_GetApiVersion();               // 1
//   bool Cinemacam_RequestCamera(const char* mod); // true: you hold the camera
//   bool Cinemacam_ReleaseCamera(const char* mod); // true: you held it and gave it back
//   bool Cinemacam_IsCameraBorrowed();             // true while any mod holds it
//   bool Cinemacam_IsCameraYours(const char* mod); // true: move the camera now (2.2.3+)
// The version changes only if one of these changes or goes away; new
// functions may be added under the same version.
#pragma once
#include <Windows.h>
namespace Cinemacam::API{
inline constexpr int kVersion=1;
using GetApiVersionFn=int(*)();
using RequestCameraFn=bool(*)(const char* modName);
using ReleaseCameraFn=bool(*)(const char* modName);
using IsCameraBorrowedFn=bool(*)();
using IsCameraYoursFn=bool(*)(const char* modName);
struct Functions{
 int version=0;
 RequestCameraFn RequestCamera=nullptr;
 ReleaseCameraFn ReleaseCamera=nullptr;
 IsCameraBorrowedFn IsCameraBorrowed=nullptr;
 IsCameraYoursFn IsCameraYours=nullptr; // optional: null before Cinemacam 2.2.3
 explicit operator bool()const{return version==kVersion&&RequestCamera&&ReleaseCamera&&IsCameraBorrowed;}
};
// Looks the functions up in the loaded Cinemacam.dll. Empty (false) if
// Cinemacam isn't loaded or its API version isn't the one this file is for.
inline Functions Get(){
 Functions f;
 HMODULE dll=GetModuleHandleW(L"Cinemacam.dll");if(!dll)return f;
 auto version=reinterpret_cast<GetApiVersionFn>(GetProcAddress(dll,"Cinemacam_GetApiVersion"));if(!version)return f;
 f.version=version();if(f.version!=kVersion)return f;
 f.RequestCamera=reinterpret_cast<RequestCameraFn>(GetProcAddress(dll,"Cinemacam_RequestCamera"));
 f.ReleaseCamera=reinterpret_cast<ReleaseCameraFn>(GetProcAddress(dll,"Cinemacam_ReleaseCamera"));
 f.IsCameraBorrowed=reinterpret_cast<IsCameraBorrowedFn>(GetProcAddress(dll,"Cinemacam_IsCameraBorrowed"));
 f.IsCameraYours=reinterpret_cast<IsCameraYoursFn>(GetProcAddress(dll,"Cinemacam_IsCameraYours"));
 return f;
}
}
