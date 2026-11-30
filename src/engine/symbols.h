#pragma once

// Engine.dll functions and data we bind by decorated export name (docs/research/engine-gfx.md; RVAs are for orientation).
// X(field, module, decorated name, required)

#define RVK_ENGINE_SYMBOLS(X)                                                                                                   \
    /* void eCGfxAdmin::InitializeAdmin(eCGfxShared::eEAPIType) (0x74e510): creates eCDX9Instance, Direct3DCreate9 */           \
    X(gfxAdminInitializeAdmin, L"Engine.dll", "?InitializeAdmin@eCGfxAdmin@@IEAAXW4eEAPIType@eCGfxShared@@@Z", true)            \
    /* static bEResult eCGfxAdmin::sEnumAdapterDesc(unsigned long, eSGfxAdapterDesc&) (0x74eb80): the pixel shader 3.0 check  \
       of eCApplication::CreateEngine, before the window; Direct3DCreate9 + DxDiag while ms_pAPIInstance is null */             \
    X(gfxAdminEnumAdapterDesc, L"Engine.dll",                                                                                   \
      "?sEnumAdapterDesc@eCGfxAdmin@@SA?AW4bEResult@@KAEAUeSGfxAdapterDesc@eCGfxShared@@@Z", false)                             \
    /* eCAPIInstance* eCGfxAdmin::ms_pAPIInstance (0xc62ad8) */                                                                 \
    X(gfxAdminApiInstance, L"Engine.dll", "?ms_pAPIInstance@eCGfxAdmin@@1PEAVeCAPIInstance@@EA", true)                          \
    /* eCAPIDevice* eCGfxContextAdmin::ms_pAPIDevice (0xc62750): the single global device pointer */                           \
    X(gfxContextAdminApiDevice, L"Engine.dll", "?ms_pAPIDevice@eCGfxContextAdmin@@1PEAVeCAPIDevice@@EA", true)              \
    /* snapshots (missing-slots.md 3, engine/vfs.h). eCVirtualFileSystem& eCVirtualFileSystem::GetInstance() (0x736450) */    \
    X(vfsGetInstance, L"Engine.dll", "?GetInstance@eCVirtualFileSystem@@SAAEAV1@XZ", false)                                     \
    /* bool eCVirtualFileSystem::MakeAbsPhysicalPath(bCString&) (0x733990) */                                                  \
    X(vfsMakeAbsPhysicalPath, L"Engine.dll", "?MakeAbsPhysicalPath@eCVirtualFileSystem@@QEAA_NAEAVbCString@@@Z", false)         \
    /* eCApplication& eCApplication::GetInstance() (0x4c64e0) */                                                               \
    X(appGetInstance, L"Engine.dll", "?GetInstance@eCApplication@@SAAEAV1@XZ", false)                                           \
    /* void eCApplication::Snapshot() (0x4bfc90): the debug snapshot key's action */                                           \
    X(appSnapshot, L"Engine.dll", "?Snapshot@eCApplication@@QEAAXXZ", false)                                                    \
    /* bCString const& eCApplication::GetLastSnapshotName() const (0x4c4040) */                                                \
    X(appGetLastSnapshotName, L"Engine.dll", "?GetLastSnapshotName@eCApplication@@QEBAAEBVbCString@@XZ", false)                 \
    /* virtual void eCApplication::Draw(HWND) (0x4c13b0): GUI, DoSnapshot, SwapScreen; hooked for [debug] snapshot_frames   \
       and the Gui phase marker */                                                                                             \
    X(appDraw, L"Engine.dll", "?Draw@eCApplication@@UEAAXPEAUHWND__@@@Z", false)                                                \
    /* window modes (engine/window_mode.*, docs/research/window-mode.md). bool eCApplication::SetResolutionEx(adapter, w, h,   \
       refresh, vsync, float, eCWindow::eEWindowMode) (0x4c02e0): every mode change; hooked (fullscreen -> monitor size) */    \
    X(appSetResolutionEx, L"Engine.dll", "?SetResolutionEx@eCApplication@@QEAA_NKKKK_NMW4eEWindowMode@eCWindow@@@Z", false)     \
    /* bool eCApplication::SetResolution(w, h, eEWindowMode) (0x4c0430), bool eCApplication::ToggleFullscreen() (0x4c01f0) */ \
    X(appSetResolution, L"Engine.dll", "?SetResolution@eCApplication@@QEAA_NKKW4eEWindowMode@eCWindow@@@Z", false)              \
    /* bEResult eCApplication::CreateGraphicsSubsystem(eSSetupWindow&, bool) (0x4c4330): needs a context (display mode) of exactly the        setup's width x height x refresh, else a fatal error; pre-hooked to resolve the configured size (display_resolve) */      X(appCreateGraphicsSubsystem, L"Engine.dll", "?CreateGraphicsSubsystem@eCApplication@@IEAA?AW4bEResult@@AEAUeSSetupWindow@@_N@Z", false)     X(appToggleFullscreen, L"Engine.dll", "?ToggleFullscreen@eCApplication@@QEAA_NXZ", false)                                   \
    /* bEResult eCDX9Device::SwapScreen(HWND, bCRect const*, bCRect const*) (0x7407b0): IDirect3DDevice9::Present +         \
       GetBackBuffer; hooked outside Vulkan mode for [debug] present_stalls (docs/research/fps-limit.md) */                   \
    X(dx9SwapScreen, L"Engine.dll", "?SwapScreen@eCDX9Device@@UEAA?AW4bEResult@@PEAUHWND__@@PEBVbCRect@@1@Z", false)           \
    /* ---- frame phase markers (engine/scene_hooks.*, docs/research/frame-phases.md; all optional) ---- */                     \
    /* void eCFrustumDatabase::Execute(eSRenderTargetDesc*) (0x66e990): one camera view (z pre-pass, shadow mask, solid,     \
       refraction copy, refracted, alpha) */                                                                                   \
    X(frustumDbExecute, L"Engine.dll", "?Execute@eCFrustumDatabase@@QEAAXPEAUeSRenderTargetDesc@1@@Z", false)                    \
    /* void eCFrustumDatabase::ExecuteShadowMap(eCShadowMapBase*) (0x66f630): a shadow map's z pass */                          \
    X(frustumDbExecuteShadowMap, L"Engine.dll", "?ExecuteShadowMap@eCFrustumDatabase@@QEAAXPEAVeCShadowMapBase@@@Z", false)      \
    /* bool eCShaderMaterialAdmin::BeginZPass(eCDepthMap*, bool, bool) (0x6b9720), EndZPass() (0x6b9910) */                   \
    X(materialBeginZPass, L"Engine.dll", "?BeginZPass@eCShaderMaterialAdmin@@QEAA_NPEAVeCDepthMap@@_N1@Z", false)                \
    X(materialEndZPass, L"Engine.dll", "?EndZPass@eCShaderMaterialAdmin@@QEAA_NXZ", false)                                      \
    /* void eCIlluminationAdmin::UpdateShadowMask() (0x5748d0): shadow maps + the screen-space shadow mask */                  \
    X(illumUpdateShadowMask, L"Engine.dll", "?UpdateShadowMask@eCIlluminationAdmin@@QEAAXXZ", false)                            \
    /* void eCModuleAdmin::DoBeginRenderSolid() (0x4cb810), DoBeginRenderAlpha() (0x4cb710), DoEndRenderAlpha() (0x4cb680) */ \
    X(moduleBeginRenderSolid, L"Engine.dll", "?DoBeginRenderSolid@eCModuleAdmin@@QEAAXXZ", false)                               \
    X(moduleBeginRenderAlpha, L"Engine.dll", "?DoBeginRenderAlpha@eCModuleAdmin@@QEAAXXZ", false)                               \
    X(moduleEndRenderAlpha, L"Engine.dll", "?DoEndRenderAlpha@eCModuleAdmin@@QEAAXXZ", false)                                   \
    /* bool eCSkydome_PS::UpdateSkydomeEnvCubemap(eCGfxImageData*) (0x6e7ed0): the sky environment cube */                    \
    X(skydomeUpdateEnvCubemap, L"Engine.dll", "?UpdateSkydomeEnvCubemap@eCSkydome_PS@@QEAA_NPEAVeCGfxImageData@@@Z", false)     \
    /* virtual bool eCImageFilterScene::OnUpdateOutput(int) (0x75cf10): the image effect's scene render (main camera) */       \
    X(imageFilterSceneUpdate, L"Engine.dll", "?OnUpdateOutput@eCImageFilterScene@@MEAA_NH@Z", false)                            \
    /* bool eCImageEffect::Execute() (0x662630): an image-effect chain (DoRender: the scene effect, then the overlay one) */   \
    X(imageEffectExecute, L"Engine.dll", "?Execute@eCImageEffect@@QEAA_NXZ", false)                                             \
    /* void eCCameraBase::Render(eSRenderTargetDesc*) (0x4f8470): the main view without an image effect */                     \
    X(cameraBaseRender, L"Engine.dll", "?Render@eCCameraBase@@QEAAXPEAUeSRenderTargetDesc@eCFrustumDatabase@@@Z", false)         \
    /* void eCRenderSystemAdmin::RenderEntity(eCFrustumDatabase&, eCGeometryEntity*) (0x66ceb0): entity previews */            \
    X(renderSystemRenderEntity, L"Engine.dll",                                                                                  \
      "?RenderEntity@eCRenderSystemAdmin@@QEAAXAEAVeCFrustumDatabase@@PEAVeCGeometryEntity@@@Z", false)                         \
    /* eCRenderContextMesh's vtable (0x9ae070); slot 2 (+0x10) = RenderRefracted (0x5c7400, a 16-byte tail-jump thunk: the    \
       slot is patched, the function is not detoured) */                                                                       \
    X(renderContextMeshVftable, L"Engine.dll", "??_7eCRenderContextMesh@@6B@", false)                                           \
    X(renderContextMeshRefracted, L"Engine.dll",                                                                                \
      "?RenderRefracted@eCRenderContextMesh@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)                           \
    /* ---- draw tags (engine/scene_hooks.*, docs/research/draw-tags.md; all optional) ---- */                                \
    /* render-context vtables: slot 0 Render(op, db), 1 RenderAlpha, 2 RenderRefracted, 3 RenderZPass; a slot is patched    \
       only when it holds the class's own exported function (the base eCRenderContext slots are one empty function) */      \
    X(rcMeshRender, L"Engine.dll", "?Render@eCRenderContextMesh@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)      \
    X(rcMeshRenderAlpha, L"Engine.dll",                                                                                         \
      "?RenderAlpha@eCRenderContextMesh@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)                               \
    X(rcMeshRenderZPass, L"Engine.dll",                                                                                         \
      "?RenderZPass@eCRenderContextMesh@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)                               \
    X(rcAnimVftable, L"Engine.dll", "??_7eCRenderContextAnimation2@@6B@", false)                                                \
    X(rcAnimRender, L"Engine.dll",                                                                                              \
      "?Render@eCRenderContextAnimation2@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)                              \
    X(rcAnimRenderAlpha, L"Engine.dll",                                                                                         \
      "?RenderAlpha@eCRenderContextAnimation2@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)                         \
    X(rcAnimRenderZPass, L"Engine.dll",                                                                                         \
      "?RenderZPass@eCRenderContextAnimation2@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)                         \
    X(rcTreeVftable, L"Engine.dll", "??_7eCRenderContextSpeedTree@@6B@", false)                                                 \
    X(rcTreeRender, L"Engine.dll",                                                                                              \
      "?Render@eCRenderContextSpeedTree@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)                               \
    X(rcTreeRenderZPass, L"Engine.dll",                                                                                         \
      "?RenderZPass@eCRenderContextSpeedTree@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)                          \
    X(rcTreeBBVftable, L"Engine.dll", "??_7eCRenderContextSpeedTreeBB@@6B@", false)                                             \
    X(rcTreeBBRender, L"Engine.dll",                                                                                            \
      "?Render@eCRenderContextSpeedTreeBB@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)                             \
    X(rcTreeBBRenderZPass, L"Engine.dll",                                                                                       \
      "?RenderZPass@eCRenderContextSpeedTreeBB@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)                        \
    X(rcVegVftable, L"Engine.dll", "??_7eCRenderContextVegetation@@6B@", false)                                                 \
    X(rcVegRender, L"Engine.dll",                                                                                               \
      "?Render@eCRenderContextVegetation@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)                              \
    X(rcVegRenderZPass, L"Engine.dll",                                                                                          \
      "?RenderZPass@eCRenderContextVegetation@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)                         \
    X(rcDebugVftable, L"Engine.dll", "??_7eCRenderContextDebug@@6B@", false)                                                    \
    X(rcDebugRender, L"Engine.dll",                                                                                             \
      "?Render@eCRenderContextDebug@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)                                   \
    /* contexts of classes without an exported vtable (eCPrecipitationRenderContext, the sky dome's): their vtable is taken    \
       from the first context the property set's CreateRenderContext returns; eCRenderContext::Render (0x7faa0) = the empty   \
       base slot (one COMDAT function for all four slots) */                                                                   \
    X(rcBaseRender, L"Engine.dll", "?Render@eCRenderContext@@UEAAXAEBVeCRenderOp2@@AEAVeCFrustumDatabase@@@Z", false)          \
    X(precipCreateContext, L"Engine.dll", "?CreateRenderContext@eCPrecipitation_PS@@UEAAPEAVeCRenderContext@@XZ", false)       \
    X(skydomeCreateContext, L"Engine.dll", "?CreateRenderContext@eCSkydome_PS@@UEAAPEAVeCRenderContext@@XZ", false)            \
    /* detoured render functions (normal prologues, unique RVAs, capstone-checked): bool eCSubMesh::Render(eCMeshResource2    \
       const*, ulong, int, eEShaderMaterialLightmapCombi, eSShaderMaterialIllumination*, float const*, bCMatrix const*, bool, \
       uchar) (0x5c7eb0) */                                                                                                    \
    X(subMeshRender, L"Engine.dll",                                                                                             \
      "?Render@eCSubMesh@@QEAA_NPEBVeCMeshResource2@@KHW4eEShaderMaterialLightmapCombi@@PEAUeSShaderMaterialIllumination@@"     \
      "PEBMPEBVbCMatrix@@_NE@Z", false)                                                                                        \
    /* void eCSkydome_PS::Render() (0x6e4730), void eCParticle_PS::Render(float) (0x5e0080), void eCStrip_PS::Render(float)   \
       (0x6feae0), bool eCDecalAdmin::RenderDecals(eCFrustumDatabase*) (0x4fc220), bool eCBillboardAdmin::RenderBillboards() \
       (0x4f0530) */                                                                                                           \
    X(skydomeRender, L"Engine.dll", "?Render@eCSkydome_PS@@QEAAXXZ", false)                                                     \
    X(particleRender, L"Engine.dll", "?Render@eCParticle_PS@@QEAAXM@Z", false)                                                  \
    X(stripRender, L"Engine.dll", "?Render@eCStrip_PS@@QEAAXM@Z", false)                                                        \
    X(decalsRender, L"Engine.dll", "?RenderDecals@eCDecalAdmin@@QEAA_NPEAVeCFrustumDatabase@@@Z", false)                        \
    X(billboardsRender, L"Engine.dll", "?RenderBillboards@eCBillboardAdmin@@QEAA_NXZ", false)                                   \
    /* eCGfxCamera* eCGfxCamera::ms_pMasterCamera (0xc62590): eCGfxCamera::Execute renders through it when set */              \
    X(gfxCameraMaster, L"Engine.dll", "?ms_pMasterCamera@eCGfxCamera@@1PEAV1@EA", false)                                        \
    /* SharedBase.dll bCString(char const*), ~bCString(), char const* GetText() const */                                       \
    X(stringCtor, L"SharedBase.dll", "??0bCString@@QEAA@PEBD@Z", false)                                                         \
    X(stringDtor, L"SharedBase.dll", "??1bCString@@QEAA@XZ", false)                                                             \
    X(stringGetText, L"SharedBase.dll", "?GetText@bCString@@QEBAPEBDXZ", false)                                                   \
    /* the weather (engine/weather.h, docs/research/ocean.md 6): eCModuleAdmin& eCModuleAdmin::GetInstance(),                     \
       eCEngineComponentBase* eCModuleAdmin::FindModule(bCString const&) const; the eCWeatherAdmin vtable (the module found       \
       by class name is checked against it); int eCWeatherAdmin::GetWeatherStatesCount() const, eCWeatherStates*                  \
       eCWeatherAdmin::GetWeatherStatesAt(int) const; bCString const& eCWeatherStates::GetName() const, float                     \
       eCWeatherStates::GetBlendFactor() const (the weight of the state in the current blend; risen-spass reads the same);        \
       bCVector const& eCWeatherAdmin::GetPlayerPosition() const (0x713ea0: the player's position the game hands the weather      \
       for its zones; the FFT ocean's near-water wave cap follows it) */                                                          \
    X(moduleAdminGetInstance, L"Engine.dll", "?GetInstance@eCModuleAdmin@@SAAEAV1@XZ", false)                                     \
    X(moduleAdminFindModule, L"Engine.dll", "?FindModule@eCModuleAdmin@@QEBAPEAVeCEngineComponentBase@@AEBVbCString@@@Z", false)  \
    X(weatherAdminVftable, L"Engine.dll", "??_7eCWeatherAdmin@@6B@", false)                                                       \
    X(weatherStatesCount, L"Engine.dll", "?GetWeatherStatesCount@eCWeatherAdmin@@QEBAHXZ", false)                                 \
    X(weatherStatesAt, L"Engine.dll", "?GetWeatherStatesAt@eCWeatherAdmin@@QEBAPEAVeCWeatherStates@@H@Z", false)                  \
    X(weatherStateName, L"Engine.dll", "?GetName@eCWeatherStates@@QEBAAEBVbCString@@XZ", false)                                   \
    X(weatherStateBlend, L"Engine.dll", "?GetBlendFactor@eCWeatherStates@@QEBAMXZ", false)                                        \
    X(weatherPlayerPosition,L"Engine.dll", "?GetPlayerPosition@eCWeatherAdmin@@QEBAAEBVbCVector@@XZ", false)                     \
    /* the water's clock (engine/weather.h gameTimeMs, docs/research/ocean.md 4.5): static eCTimer& eCTimer::GetInstance()        \
       (0x4ceef0), unsigned long eCTimer::GetGameTime() const (0x4ceee0: the game time in ms, the sum of the scaled frame        \
       times; it stands still under the time freeze; risen-spass RE.md 60), unsigned long eCApplication::GetAppState() const     \
       (0x4c1ad0: 8 = the time freeze) */                                                                                         \
    X(timerGetInstance, L"Engine.dll", "?GetInstance@eCTimer@@SAAEAV1@XZ", false)                                                 \
    /* ---- the hemisphere light (engine/hemisphere.*, docs/research/rtgi.md 17) ---- */                                          \
    /* virtual void eCHemisphere_PS::AddToLightList(eSShaderMaterialLightList&) (0x593c20): updates the hemisphere's SH when    \
       dirty and copies it (7 registers in the c15..c21 layout) to list +0xb8, its indoor colour to list +0x128 */              \
    X(hemisphereAddToLightList, L"Engine.dll", "?AddToLightList@eCHemisphere_PS@@UEAAXAEAUeSShaderMaterialLightList@@@Z", false) \
    /* virtual void eCDirectionalLight_PS::AddToLightList(eSShaderMaterialLightList&) (0x591d90, engine/scene_light.*): the first directional   \
       light of a set (list byte +0 = 0): list +0x04 colour x intensity (c22), +0x14 specular x intensity (c23), +0x24 = -direction (c24) */  \
    X(directionalLightAddToLightList, L"Engine.dll", "?AddToLightList@eCDirectionalLight_PS@@MEAAXAEAUeSShaderMaterialLightList@@@Z", false) \
    /* illumination census (engine/illum_census.*, frame-ownership.md F0): eCLightSet::UpdateIllumination 0x579c70, eCIlluminated_PS::UpdateIllumination 0x595300, SetLightSet 0x5972e0, eCIlluminationAdmin::UpdateLightSets 0x575130 (once per frame) */ \
    X(lightSetUpdateIllumination, L"Engine.dll", "?UpdateIllumination@eCLightSet@@QEAA_NXZ", false)                              \
    X(illumPsUpdateIllumination, L"Engine.dll", "?UpdateIllumination@eCIlluminated_PS@@QEAAXXZ", false)                          \
    X(illumPsDestroy, L"Engine.dll", "?Destroy@eCIlluminated_PS@@UEAAXXZ", false)                                                  \
    X(illumPsSetLightSet, L"Engine.dll", "?SetLightSet@eCIlluminated_PS@@QEAAXPEAVeCLightSet@@@Z", false)                        \
    X(illumAdminUpdateLightSets, L"Engine.dll", "?UpdateLightSets@eCIlluminationAdmin@@IEAAXXZ", false)                          \
    /* virtual eCDynamicLight_PS::UpdateIllumination 0x593570 (vtable slot 0x2c0 of every dynamic light class; OnUpdatedWorldMatrix 0x593080 jumps to it): an   \
       INLINED copy of eCLightSet::UpdateIllumination for each light set of the light (this +0x30 eCLightSet* array, count +0x38): clears the set's list and    \
       re-adds every light (vt+0x2e8) without calling eCLightSet::UpdateIllumination (frame-ownership.md 14.30) */                                              \
    X(dynLightUpdateIllumination, L"Engine.dll", "?UpdateIllumination@eCDynamicLight_PS@@MEAAXXZ", false)                        \
    /* ---- the world's lights (engine/lights.*, docs/research/rtgi.md 19): the illumination admin (found through the `this` of   \
       its calls), its dynamic light array (+0x38, data +0x40, count +0x48) and static light sphere tree (+0x68) ---- */         \
    X(illuminationFindWighted, L"Engine.dll", "?FindWightedStaticLights@eCIlluminationAdmin@@QEAAHPEAUeSWightedStaticLight@1@KAEBVbCBox@@PEAVeCPortalRoom_PS@@@Z", false) \
    X(illuminationRegisterDynamic, L"Engine.dll", "?RegisterDynamicLightPS@eCIlluminationAdmin@@QEAA?AW4bEResult@@PEAVeCDynamicLight_PS@@@Z", false) \
    X(pointLightAddToLightList, L"Engine.dll", "?AddToLightList@eCPointLight_PS@@UEAAXAEAUeSShaderMaterialLightList@@@Z", false) \
    X(pointLightVftable, L"Engine.dll", "??_7eCPointLight_PS@@6B@", false)                                                       \
    X(staticPointLightVftable, L"Engine.dll", "??_7eCStaticPointLight_PS@@6B@", false)                                           \
    X(staticAmbientLightVftable, L"Engine.dll", "??_7eCStaticAmbientLight_PS@@6B@", false)                                       \
    /* ---- sun cascades (engine/shadow_maps.*, docs/research/shadows.md 3) ---- */                                            \
    /* bool eCCascadeShadowMap::RenderShadowMaps() (0x59f200): fits and renders every cascade, each frame (reads MaxDistance  \
       +0x1c, LogSplitFactor +0x20) */                                                                                         \
    /* virtual void eCDirectionalLight_PS::UpdateShadowMaps() (0x591fb0): +0x80 the sun's true direction (the direction the light      \
       travels), +0x8c a copy that follows it only after a turn of ~0.5 degree (handed to the cascade object +0x10) */                  \
    X(directionalLightUpdateShadowMaps, L"Engine.dll", "?UpdateShadowMaps@eCDirectionalLight_PS@@UEAAXXZ", false)                      \
    X(cascadeRenderShadowMaps, L"Engine.dll", "?RenderShadowMaps@eCCascadeShadowMap@@QEAA_NXZ", false)                          \
    /* void eCCascadeShadowMap::SetShadowMapSize(int const&) (0x59f600): +0x24, frees the splits; SetSplitCount(int const&)   \
       (0x59f650): creates them (map size, bias, cameras) */                                                                   \
    X(cascadeSetShadowMapSize, L"Engine.dll", "?SetShadowMapSize@eCCascadeShadowMap@@QEAAXAEBH@Z", false)                       \
    X(cascadeSetSplitCount, L"Engine.dll", "?SetSplitCount@eCCascadeShadowMap@@QEAAXAEBH@Z", false)                             \
    /* ---- detail distances (engine/lod.*, docs/research/lod.md) ---- */                                                       \
    /* void eCWraper_SpeedTreeRT::UpdateLoD(bCVector const&) (0x6f8f30): the tree's LOD from the camera distance, its LOD      \
       limits scaled by the factor +0x30 for the computation; GetBillboardFadeValues(float&, float&) (0x6f8a00): the same      \
       limits x factor -> the billboard fade range */                                                                          \
    X(speedTreeUpdateLoD, L"Engine.dll", "?UpdateLoD@eCWraper_SpeedTreeRT@@QEAAXAEBVbCVector@@@Z", false)                     \
    X(speedTreeBillboardFade, L"Engine.dll", "?GetBillboardFadeValues@eCWraper_SpeedTreeRT@@QEAAXAEAM0@Z", false)             \
    /* void eCRenderContextMesh::UpdateLoD(eCFrustumDatabase&) (0x5c74b0): picks the mesh LOD against eCMesh_PS's ranges      \
       (+0x60 float[], count +0x6c) */                                                                                         \
    X(meshUpdateLoD, L"Engine.dll", "?UpdateLoD@eCRenderContextMesh@@UEAAXAEAVeCFrustumDatabase@@@Z", false)                  \
    /* void eCFrustumDatabase::UpdateFromAppTemplate() (0x6708a0): copies eCRenderSystemAdmin's caps template (+0x70..0x97)   \
       into the database (+0x1590..), among them the view range factor +0x15b4 (always 1.0 in the game) */                     \
    X(frustumUpdateFromApp, L"Engine.dll", "?UpdateFromAppTemplate@eCFrustumDatabase@@QEAAXXZ", false)                        \
    /* the object draw distance's other gates (lod.md 6): bool eCPrefetchAdmin::GetPrefetchSphere(eCGeometryEntity*,         \
       bCSphere&) (0x6967e0: the cache-in sphere, radius = CacheInRange or bound + ViewRange / the default EntityROI);       \
       void eCPrefetchAdmin::SetDefaultCacheInRange(float) (0x695c10: re-evaluates every entity's sphere when the value       \
       changes); eECullStatus eCFrustumElementItem::CullTree(eCFrustumDatabase&) (0x6711a0: a parent entity's subtree cull    \
       with its raw ViewRange) */                                                                                              \
    /* gpu scene (docs/research/gpu-scene.md): the entity table's change signals: eCPrefetchAdmin::OnEntityCachedIn (0x696120) / OnEntityCachedOut (0x696040), eCEntityAdmin::NotifyDeleteEntities (0x695310), the world matrix notifies (0x69e8a0 / 0x6a8d70) */ \
    X(prefetchEntityCachedIn, L"Engine.dll", "?OnEntityCachedIn@eCPrefetchAdmin@@QEAAXPEAVeCGeometryEntity@@@Z", false)             \
    X(prefetchEntityCachedOut, L"Engine.dll", "?OnEntityCachedOut@eCPrefetchAdmin@@QEAAXPEAVeCGeometryEntity@@@Z", false)           \
    X(entityAdminNotifyDelete, L"Engine.dll", "?NotifyDeleteEntities@eCEntityAdmin@@QEAAXPEAVeCEntity@@@Z", false)                   \
    X(dynEntityWorldMatrix, L"Engine.dll", "?OnUpdatedWorldMatrix@eCDynamicEntity@@MEAAXAEBVbCMatrix@@0@Z", false)                  \
    X(geoEntityWorldMatrix, L"Engine.dll", "?OnUpdatedWorldMatrix@eCGeometryEntity@@MEAAXAEBVbCMatrix@@0@Z", false)                  \
    X(prefetchGetSphere, L"Engine.dll", "?GetPrefetchSphere@eCPrefetchAdmin@@QEAA_NPEAVeCGeometryEntity@@AEAVbCSphere@@@Z", false) \
    /* void eCPrefetchAdmin::CacheEntities(bCVector const&, unsigned char, bool, bool) (0x6969c0): the per-frame cache-in walk of the         scene's sphere tree (OnPreRender); its two bools gate the walks (lod.md 7, performance.md 14) */                              X(prefetchCacheEntities, L"Engine.dll", "?CacheEntities@eCPrefetchAdmin@@QEAAXAEBVbCVector@@E_N1@Z", false)                      X(prefetchSetDefaultRange, L"Engine.dll", "?SetDefaultCacheInRange@eCPrefetchAdmin@@QEAAXM@Z", false)                       \
    /* eCShaderPoolEllement* eCShaderMaterialAdmin::CompileShaderPoolEllement(eSGfxHLSLShaderSrc const&, eEShaderMaterialVersion, \
       unsigned long) (0x6b8140): every material shader request (pool hits too): effect, entry, profile, final macro list */    \
    X(shaderPoolCompile, L"Engine.dll",                                                                                         \
      "?CompileShaderPoolEllement@eCShaderMaterialAdmin@@IEAAPEAVeCShaderPoolEllement@@AEBUeSGfxHLSLShaderSrc@eCGfxShared@@W4eEShaderMaterialVersion@@K@Z", \
      false)                                                                                                                    \
    X(frustumItemCullTree, L"Engine.dll",                                                                                       \
      "?CullTree@eCFrustumElementItem@@QEAA?AW4eECullStatus@eCFrustumFilter@@AEAVeCFrustumDatabase@@@Z", false)                \
    /* ---- high fps compatibility (engine/high_fps.*, docs/research/fps-limit.md 12): float eCTimer::GetFrameTimeInSeconds()  \
       const (0x4ced50); Game.dll gCCharacterMovement_PS::GetCurrentPosition (0x8dccb0, bCVector by value) and                 \
       SetCurrentPosition(bCVector const&, bool, bool) (0x8edfb0) ---- */                                                      \
    X(timerFrameTimeSeconds, L"Engine.dll", "?GetFrameTimeInSeconds@eCTimer@@QEBAMXZ", false)                                   \
    X(movementGetPosition, L"Game.dll", "?GetCurrentPosition@gCCharacterMovement_PS@@QEBA?AVbCVector@@XZ", false)               \
    X(movementSetPosition, L"Game.dll", "?SetCurrentPosition@gCCharacterMovement_PS@@IEAAXAEBVbCVector@@_N1@Z", false)           \
    X(timerGetGameTime, L"Engine.dll", "?GetGameTime@eCTimer@@QEBAKXZ", false)                                                    \
    X(appGetAppState, L"Engine.dll", "?GetAppState@eCApplication@@QEBAKXZ", false)                                              \
    /* ---- the material graph (engine/materials.*, docs/research/rt-albedo-facts.md 1): eCShaderBase* eCShaderBase::         \
       ms_pActiveShader (0xc62970, set by ExecuteShaderConstants 0x6d2f90), the shader / colour-source vtables ---- */         \
    X(shaderBaseActiveShader, L"Engine.dll", "?ms_pActiveShader@eCShaderBase@@1PEAV1@EA", false)                                \
    X(shaderDefaultVftable, L"Engine.dll", "??_7eCShaderDefault@@6B@", false)                                                   \
    X(shaderLeafsVftable, L"Engine.dll", "??_7eCShaderLeafs@@6B@", false)                                                       \
    X(colorSrcSamplerVftable, L"Engine.dll", "??_7eCColorSrcSampler@@6B@", false)                                               \
    X(colorSrcCombinerVftable, L"Engine.dll", "??_7eCColorSrcCombiner@@6B@", false)                                             \
    X(colorSrcBlendVftable, L"Engine.dll", "??_7eCColorSrcBlend@@6B@", false)                                                   \
    X(colorSrcMaskVftable, L"Engine.dll", "??_7eCColorSrcMask@@6B@", false)                                                     \
    X(colorSrcCubeSamplerVftable, L"Engine.dll", "??_7eCColorSrcCubeSampler@@6B@", false)                                       \
    X(colorSrcConstantVftable, L"Engine.dll", "??_7eCColorSrcConstant@@6B@", false)                                             \
    X(colorSrcVertexColorVftable, L"Engine.dll", "??_7eCColorSrcVertexColor@@6B@", false)                                       \
    /* the render context kinds (a context's +0 is its vftable) */                                                              \
    X(ctxMeshVftable, L"Engine.dll", "??_7eCRenderContextMesh@@6B@", false)                                                     \
    X(ctxAnimationVftable, L"Engine.dll", "??_7eCRenderContextAnimation2@@6B@", false)                                          \
    X(ctxSpeedTreeVftable, L"Engine.dll", "??_7eCRenderContextSpeedTree@@6B@", false)                                           \
    X(ctxSpeedTreeBBVftable, L"Engine.dll", "??_7eCRenderContextSpeedTreeBB@@6B@", false)                                       \
    X(ctxVegetationVftable, L"Engine.dll", "??_7eCRenderContextVegetation@@6B@", false)                                       \
    /* N5.1 static ops (native/static_ops.*): the material shader class, its global constants (c31..c231), the application   \
       (camera far / obstacle), the master fog override (eCGfxFog::Execute) */                                                 \
    X(shaderDefaultGlobalConstants, L"Engine.dll",                                                                              \
      "?ms_pGlobalShaderConstants@eCShaderDefault@@1PEAVeCGlobalShaderConstantsDefault@1@EA", false)                            \
    X(appInstancePtr, L"Engine.dll", "?ms_pApplication@eCApplication@@1PEAV1@EA", false)                                        \
    X(gfxMasterFog, L"Engine.dll", "?ms_pMasterFog@eCGfxFog@@1PEAV1@EA", false)                                                 \
    /* N5.2 scene ops, decals (native/static_ops_nonop.cpp): the entity proxy's resolver (a decal's entity is the fast path   \
       when its vtable slot +8 is this function), the decal queue's comparator, SharedBase's bCVector transforms */            \
    X(entityProxyResolve, L"Engine.dll", "?ResolveEntity@eCEntityProxy@@MEAAPEAVeCEntity@@XZ", false)                         \
    X(decalSortRenderQueue, L"Engine.dll", "?SortRenderQueue@eCDecalAdmin@@KAHPEBX0@Z", false)                                 \
    X(vectorTransform, L"SharedBase.dll", "?Transform@bCVector@@QEAAXAEBVbCMatrix@@@Z", false)                                  \
    X(vectorTransformDirection, L"SharedBase.dll", "?TransformDirection@bCVector@@QEAAXAEBVbCMatrix@@@Z", false)                \
    /* N5.2c scene ops, sky dome + opaque billboards (native/static_ops_sky.cpp, static_ops_nonop.cpp): the active camera     \
       (eCSkydome_PS::Render rewrites its matrices), SharedBase's bCMatrix functions the sky's camera hack and SetCamera call  \
       (Invert, operator*, operator*=, GetInverted), the sky dome's shader class, the billboard queue's comparator */          \
    X(gfxActiveCamera, L"Engine.dll", "?ms_pActiveCamera@eCGfxCamera@@1PEAV1@EA", false)                                       \
    X(shaderSkyDomeVftable, L"Engine.dll", "??_7eCShaderSkyDome@@6B@", false)                                                   \
    X(billboardSortRenderQueue, L"Engine.dll", "?SortRenderQueue@eCBillboardAdmin@@KAHPEBX0@Z", false)                         \
    X(matrixInvert, L"SharedBase.dll", "?Invert@bCMatrix@@QEAAXXZ", false)                                                     \
    X(matrixMul, L"SharedBase.dll", "??DbCMatrix@@QEBA?AV0@AEBV0@@Z", false)                                                   \
    X(matrixMulAssign, L"SharedBase.dll", "??XbCMatrix@@QEAAAEAV0@AEBV0@@Z", false)                                            \
    X(matrixGetInverted, L"SharedBase.dll", "?GetInverted@bCMatrix@@QEBA?AV1@XZ", false)                                       \
    /* eEResourceState eCResource2::RequestData(eEResourceLoadMode) (0x684100): queues a resource's data (mode 1 = what the render code passes) */ \
    X(resourceRequestData, L"Engine.dll", "?RequestData@eCResource2@@QEAA?AW4eEResourceState@@W4eEResourceLoadMode@@@Z", false)     /* N5.5c effect draws (native/effect_ops.*): eCImageFilterEffect::ExecuteEffect (0x75af70: the technique's passes + the quad;        vtable +0x1b8 of every effect filter incl. eCImageFilterShadowMask), eCImageFilterCopy::OnUpdateOutput (0x665640: the          mask's 1/4 depth copy), the material admin, SharedBase's scaling, the image filters' vtables */                              X(imageFilterExecuteEffect, L"Engine.dll", "?ExecuteEffect@eCImageFilterEffect@@MEAAXXZ", false)                               X(imageFilterCopyUpdate, L"Engine.dll", "?OnUpdateOutput@eCImageFilterCopy@@MEAA_NH@Z", false)                                   X(materialAdminGetInstance, L"Engine.dll", "?GetInstance@eCShaderMaterialAdmin@@SAPEAV1@XZ", false)                              X(imageFilterCopyVftable, L"Engine.dll", "??_7eCImageFilterCopy@@6B@", false)                                                   X(imageFilterEffectVftable, L"Engine.dll", "??_7eCImageFilterEffect@@6B@", false)                                               X(imageFilterShadowMaskVftable, L"Engine.dll", "??_7eCImageFilterShadowMask@@6B@", false)                                       X(imageFilterTextureVftable, L"Engine.dll", "??_7eCImageFilterTexture@@6B@", false)                                             X(imageFilterTextureRandomVftable, L"Engine.dll", "??_7eCImageFilterTextureRandom@@6B@", false)                                 X(matrixSetToScaling, L"SharedBase.dll", "?SetToScaling@bCMatrix@@QEAAXM@Z", false)                                             X(matrixSetToScalingVector, L"SharedBase.dll", "?SetToScaling@bCMatrix@@QEAAXAEBVbCVector@@@Z", false)                           X(matrixSetIdentity, L"SharedBase.dll", "?SetIdentity@bCMatrix@@QEAAXXZ", false)                                               /* N5.5c shadow view setup (native/effect_ops_setup.cpp): eCShadowMapBase::RenderShadowMap (0x5a1070: target, clear,             UpdateCamera, the scene, reset), the cascade fit's SharedBase functions (eCCascadeShadowMap::RenderShadowMaps 0x59f200) */     X(shadowMapBaseRender, L"Engine.dll", "?RenderShadowMap@eCShadowMapBase@@UEAA_NXZ", false)                                      X(matrixLookAt, L"SharedBase.dll", "?LookAt@bCMatrix@@QEAAXAEBVbCVector@@@Z", false)                                             X(vectorNormalize, L"SharedBase.dll", "?Normalize@bCVector@@QEAAAEBV1@XZ", false)                                                X(vectorMulMatrix, L"SharedBase.dll", "??XbCVector@@QEAAAEAV0@AEBVbCMatrix@@@Z", false)                                           X(boxSetMinMax, L"SharedBase.dll", "?SetBox@bCBox@@QEAAXAEBVbCVector@@0@Z", false)                                               X(boxSetCentreRadius, L"SharedBase.dll", "?SetBox@bCBox@@QEAAXAEBVbCVector@@M@Z", false)                                         X(boxSetCopy, L"SharedBase.dll", "?SetBox@bCBox@@QEAAXAEBV1@@Z", false)                                                         X(frustumFromBox, L"SharedBase.dll", "??0bCFrustum@@QEAA@AEBVbCBox@@@Z", false)                                                  X(frustumInvTransform, L"SharedBase.dll", "?InvTransform@bCFrustum@@QEAAXAEBVbCMatrix@@@Z", false)                               X(frustumTransform, L"SharedBase.dll", "?Transform@bCFrustum@@QEAAXAEBVbCMatrix@@@Z", false)                                     X(frustumNormalize, L"SharedBase.dll", "?Normalize@bCFrustum@@QEAAXXZ", false)                                                   X(frustumGetVertex, L"SharedBase.dll", "?GetVertex@bCFrustum@@QEBA?AVbCVector@@H@Z", false)                                      X(sphereInvalidate, L"SharedBase.dll", "?Invalidate@bCSphere@@QEAAXXZ", false)                                                   X(sphereMerge, L"SharedBase.dll", "?Merge@bCSphere@@QEAAXAEBVbCVector@@@Z", false)     /* N5.8: the point-light atlas (eCPackedShadowMap::RenderShadowMap 0x5a08f0) and the mask's PSSM pass (eCImageFilterShadowMask::UpdatePackedShadowMapVisual 0x669e00, the cell-frustum / camera-sphere test) */ X(packedShadowMapRender, L"Engine.dll", "?RenderShadowMap@eCPackedShadowMap@@UEAA_NXZ", false) X(maskUpdatePackedVisual, L"Engine.dll", "?UpdatePackedShadowMapVisual@eCImageFilterShadowMask@@IEAA_NPEAVeCPackedShadowMap@@AEBVbCMatrix@@@Z", false) X(frustumCtor, L"SharedBase.dll", "??0bCFrustum@@QEAA@XZ", false) X(frustumDtor, L"SharedBase.dll", "??1bCFrustum@@QEAA@XZ", false) X(frustumSetFrustum, L"SharedBase.dll", "?SetFrustum@bCFrustum@@QEAAXAEBVbCMatrix@@@Z", false) X(frustumIntersectsSphere, L"SharedBase.dll", "?Intersects@bCFrustum@@QEBA_NAEBVbCSphere@@@Z", false) X(vectorGetTransformed, L"SharedBase.dll", "?GetTransformed@bCVector@@QEBA?AV1@AEBVbCMatrix@@@Z", false) X(sharedCosf, L"SharedBase.dll", "g_cosf", false)                                                   \
    /* N5.7 post chain + GUI (native/effect_ops_post.cpp, effect_ops_gui.cpp): the image filters' classes, eCSprite::Flush (0x757d10:   \
       the sprite batcher's records -> batches), eCIlluminationAdmin::GetSkydome, eCGfxEffect's Execute skip state, SharedBase's   \
       epsilon (FOCALRANGENEAR) */                                                                                               \
    X(imageFilterSceneVftable, L"Engine.dll", "??_7eCImageFilterScene@@6B@", false)                                              \
    X(imageFilterImageEffectVftable, L"Engine.dll", "??_7eCImageFilterImageEffect@@6B@", false)                                  \
    X(imageFilterImageVftable, L"Engine.dll", "??_7eCImageFilterImage@@6B@", false)                                              \
    X(spriteFlush, L"Engine.dll", "?Flush@eCSprite@@QEAAXXZ", false)                                                             \
    X(illumGetSkydome, L"Engine.dll", "?GetSkydome@eCIlluminationAdmin@@QEAAPEAVeCSkydome_PS@@XZ", false)                         \
    X(gfxEffectOptimize, L"Engine.dll", "?ms_bOptimize@eCGfxEffect@@1_NA", false)                                                \
    X(gfxEffectReset, L"Engine.dll", "?ms_bReset@eCGfxEffect@@1_NA", false)                                                      \
    X(gfxEffectActive, L"Engine.dll", "?ms_pActiveEffect@eCGfxEffect@@1PEAV1@EA", false)                                       \
    /* O2a lean ops (native/static_ops_lean.cpp, opt-side-effects-mesh.md 7): the engine functions whose side effects the lean \
       path runs instead of the slots (all unique exports, none COMDAT-folded) */                                              \
    X(meshBindLightmaps, L"Engine.dll", "?BindLightmaps@eCMeshResource2@@QEAA?AW4eEShaderMaterialLightmapCombi@@W4eEResourceLoadMode@@@Z", false) \
    X(meshSortRenderInstances, L"Engine.dll", "?SortRenderInstances@eCMeshResource2@@QEAAXXZ", false)                          \
    X(decalCreateBuffers, L"Engine.dll", "?CreateBuffers@eCDecalAdmin@@IEAA_NXZ", false)                                       \
    X(decalCreateDefaultShader, L"Engine.dll", "?CreateDefaultShader@eCDecalAdmin@@IEAA_NXZ", false)                           \
    X(billboardCreateBuffers, L"Engine.dll", "?CreateBuffers@eCBillboardAdmin@@IEAA_NXZ", false)                               \
    X(billboardCreateDefaultMaterial, L"Engine.dll", "?CreateDefaultMaterial@eCBillboardAdmin@@IEAA_NXZ", false)               \
    X(skydomeCreateBuffers, L"Engine.dll", "?CreateBuffers@eCSkydome_PS@@IEAA_NXZ", false)                                     \
    X(skydomeCreateStars, L"Engine.dll", "?CreateStars@eCSkydome_PS@@IEAA_NXZ", false)                                         \
    X(skydomeCreateMoon, L"Engine.dll", "?CreateMoon@eCSkydome_PS@@IEAA_NXZ", false)                                           \
    X(skyObjectSetBillboardRenderCount, L"Engine.dll", "?SetBillboardRenderCount@eCSkyObject@@QEAA_NK@Z", false)               \
    X(texScaleSetScale, L"Engine.dll", "?SetScale@eCTexCoordSrcScale@@QEAAXAEBVbCVector2@@@Z", false)                          \
    X(texScrollerSetDirection, L"Engine.dll", "?SetDirection@eCTexCoordSrcScroller@@QEAAXAEBVbCVector2@@@Z", false)            \
    /* O2b lean ops (opt-side-effects-anim.md): the animated / simulated kinds' engine functions */                             \
    X(actorUpdateRenderMatrices, L"Engine.dll", "?UpdateRenderMatrices@eCWrapper_emfx3ActorInstance@@QEAA_NK@Z", false)         \
    X(particleModuleGetInstance, L"Engine.dll", "?GetInstance@eCParticleModule@@SAAEAV1@XZ", false)                             \
    X(particleGetMasterInstance, L"Engine.dll", "?GetMasterInstance@eCParticleModule@@QEAAPEAVeCParticle_PS@@PEBV2@@Z", false)  \
    X(particleDepthSort, L"Engine.dll", "?DepthSortParticles@eCParticle_PS@@IEAAXXZ", false)                                    \
    X(particleCreateVertices, L"Engine.dll", "?CreateVertices@eCParticle_PS@@IEAA_NXZ", false)                                  \
    X(particleCreateMaterial, L"Engine.dll", "?CreateMaterial@eCParticle_PS@@QEAA_NXZ", false)                                  \
    X(particleCreateImage, L"Engine.dll", "?CreateImage@eCParticle_PS@@IEAA_NXZ", false)                                        \
    X(particleOnProcess, L"Engine.dll", "?OnProcess@eCParticle_PS@@UEAAXXZ", false)                                             \
    X(stripCreateVertices, L"Engine.dll", "?CreateVertices@eCStrip_PS@@IEAA_NXZ", false)                                        \
    X(streaksCreateBuffers, L"Engine.dll", "?CreateBuffers@eCLightStreaks_PS@@IEAA_NXZ", false)                                 \
    /* F2e-1 dependency events (engine/dep_events.*, frame-ownership.md 7.30): the resource cache's state transitions, the lightmap / shader pointer writers (unique exports) */ \
    X(resCacheLoadData, L"Engine.dll", "?LoadData@eCResourceCache2@@AEAAXPEAVeCResource2@@AEAVCFXVirtualFile@@@Z", false)      \
    X(resCacheQueueData, L"Engine.dll", "?QueueData@eCResourceCache2@@AEAAXPEAVeCResource2@@W4eEResourceLoadMode@@@Z", false)    \
    X(resCacheFlushResource, L"Engine.dll", "?FlushResource@eCResourceCache2@@AEAAIPEAVeCResource2@@@Z", false)                \
    X(meshOnLightmapChanged, L"Engine.dll", "?OnLightmapChanged@eCMeshResource2@@AEAAXXZ", false)                              \
    X(materialSetShader, L"Engine.dll", "?SetShader@eCMaterialResource2@@QEAAXPEAVeCShaderBase@@@Z", false)                    \
    X(sharedEpsilon, L"SharedBase.dll", "g_fEpsilon", false)

namespace rvk::engine {

struct Symbols {
#define RVK_SYMBOL_FIELD(field, module, name, required) void* field = nullptr;
    RVK_ENGINE_SYMBOLS(RVK_SYMBOL_FIELD)
#undef RVK_SYMBOL_FIELD
};

// Resolves every symbol; returns false (and logs) when a required one is missing.
bool resolveSymbols();
const Symbols& sym();

}  // namespace rvk::engine
