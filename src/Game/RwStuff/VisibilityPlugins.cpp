#include <new>
#include "VisibilityPlugins.h"
#include "handy.h"
#include "lights.h"
#include "../Animation/AnimManagerData.h"
#include "../Core/Camera.h"
#include "../Core/Entity.h"
#include "../Core/Game.h"
#include "../Core/ModelIndices.h"
#include "../Core/World.h"
#include "../Maths/Maths.h"
#include "../ModelInfo/BaseModelInfo.h"
#include "../ModelInfo/ClumpModelInfo.h"
#include "../ModelInfo/ModelInfo.h"
#include "../ModelInfo/VehicleModelInfo.h"
#include "../Peds/Ped.h"
#include "../Peds/PedIK.h"
#include "../Vehicles/Vehicle.h"
#include "../Weapons/WeaponInfo.h"

#include <rphanim.h>
// the original's file works out Camera.h and handlingMgr.h's constants at startup (8556e0-855780, #383)
#include "../Vehicles/handlingMgr.h"
#include "../Core/Renderer.h"
#if defined(PLATFORM_VITA)
#include "PipelinePlugin.h"
#include "../Pipes/MBR/CustomCarEnvMapPipeline.h"
#endif


// The file's own square macro, as Android's VisibilityPlugins.cpp has it (since its first draft), not a stand-in for
// Maths.h's CMaths::Sqr, which libGTASA inlines in no VisibilityPlugins.cpp function. With CMaths::Sqr,
// SetRenderWareCamera, RenderPedCB and VehicleVisibilityCB differ
#define SQR(x) ((x) * (x))

#define rwID_VISIBILITYATOMIC 0x0253F200
#define rwID_VISIBILITYCLUMP 0x0253F201
#define rwID_VISIBILITYFRAME 0x0253F202

typedef RwBool (*ClumpVisibilityCallback)(RpClump *);

struct AtomicVisibilityPlugin
{
    int16 m_modelId;
    uint16 m_flags;
};

struct FrameVisibilityPlugin
{
    s_native m_hierarchyId;  // a CClumpModelInfo * (#4421)
};

struct ClumpVisibilityPlugin
{
    ClumpVisibilityCallback m_visibilityCB;
    int32 m_alpha;
};

#define ATOMICPLG(atom, var) (RWPLUGINOFFSET(AtomicVisibilityPlugin, atom, ms_atomicPluginOffset)->var)
#define FRAMEPLG(frame, var) (RWPLUGINOFFSET(FrameVisibilityPlugin, frame, ms_framePluginOffset)->var)
#define CLUMPPLG(clump, var) (RWPLUGINOFFSET(ClumpVisibilityPlugin, clump, ms_clumpPluginOffset)->var)

RwInt32 CVisibilityPlugins::ms_atomicPluginOffset = -1;
RwInt32 CVisibilityPlugins::ms_framePluginOffset = -1;
RwInt32 CVisibilityPlugins::ms_clumpPluginOffset = -1;
// real name unknown: nothing in the original refers to c88054-c88057, between ms_pCameraPosn and the header constants
// (was the end of unk_c88050); defined ahead of what it follows, as the precompiled header lays out the last defined
// first
int32 visibilityPluginsUnreferencedWord;
RwV3d *CVisibilityPlugins::ms_pCameraPosn;
#if defined(PLATFORM_VITA)
/* build 95 vehsplit: atomics whose opaque meshes already drew in
   the opaque phase; their sorted alpha-list draw keeps only the
   alpha/glass meshes, in the current order */
static RpAtomic *s_vitaVehSplitAtomics[64];
static int s_vitaVehSplitCount = 0;
static bool VitaVehSplitMark(RpAtomic *pAtomic)
{
    if (s_vitaVehSplitCount >= 64)
        return false;
    s_vitaVehSplitAtomics[s_vitaVehSplitCount++] = pAtomic;
    return true;
}
static bool VitaVehSplitTake(RpAtomic *pAtomic)
{
    for (int i = 0; i < s_vitaVehSplitCount; i++)
        if (s_vitaVehSplitAtomics[i] == pAtomic)
        {
            s_vitaVehSplitAtomics[i] = s_vitaVehSplitAtomics[--s_vitaVehSplitCount];
            return true;
        }
    return false;
}
#endif
RwCamera *CVisibilityPlugins::ms_pCamera;
// real name unknown: nothing in the original refers to c88048-c8804b, between ms_vehicleLod0RenderMultiPassDist and
// ms_pCamera (was the end of unk_c88044)
int32 visibilityPluginsUnreferencedWord2;
CLinkList<CVisibilityPlugins::AlphaObjectInfo> CVisibilityPlugins::m_alphaList;
CLinkList<CVisibilityPlugins::AlphaObjectInfo> CVisibilityPlugins::m_alphaBoatAtomicList;
CLinkList<CVisibilityPlugins::AlphaObjectInfo> CVisibilityPlugins::m_alphaEntityList;
CLinkList<CVisibilityPlugins::AlphaObjectInfo> CVisibilityPlugins::m_alphaUnderwaterEntityList;
CLinkList<CVisibilityPlugins::AlphaObjectInfo> CVisibilityPlugins::m_alphaReallyDrawLastList;
float CVisibilityPlugins::ms_vehicleLod0RenderMultiPassDist;
float CVisibilityPlugins::ms_vehicleLod0Dist;
float CVisibilityPlugins::ms_vehicleLod1Dist;
float CVisibilityPlugins::ms_bigVehicleLod0Dist;
float CVisibilityPlugins::ms_pedLodDist;
float CVisibilityPlugins::ms_pedFadeDist;
float CVisibilityPlugins::ms_cullCompsDist;
float CVisibilityPlugins::ms_cullBigCompsDist;
CLinkList<CPed *> CVisibilityPlugins::ms_weaponPedsForPC;

float gVehicleDistanceFromCamera;
static float gAngleWithHorizontal;

// The float literals left bare in this file are tuning (forces, speeds, distances, times, scales) and arithmetic, most
// used once with no meaning beyond it. Android's VisibilityPlugins.cpp has 33 of their 33 values as literals too, and
// no name is known for them, so they stay numbers (#4452).

inline void CVisibilityPlugins::RenderVehicleCB_ControlRenderMultiPassLOD(RpAtomic *pAtomic,
                                                                          float vehicleDistanceFromCamera)
{
    if (vehicleDistanceFromCamera < ms_vehicleLod0RenderMultiPassDist)
        ClearAtomicFlag(pAtomic, VEHICLE_ATOMIC_PIPE_NO_EXTRA_PASSES_LOD);
    else
        SetAtomicFlag(pAtomic, VEHICLE_ATOMIC_PIPE_NO_EXTRA_PASSES_LOD);
}

void *CVisibilityPlugins::AtomicConstructor(void *atom, RwInt32 offset, RwInt32 size)
{
    ATOMICPLG(atom, m_modelId) = -1;
    ATOMICPLG(atom, m_flags) = 0;
    return atom;
}

void *CVisibilityPlugins::AtomicCopyConstructor(void *pDestAtom, const void *pSrcAtom, RwInt32 offset, RwInt32 size)
{
    ATOMICPLG(pDestAtom, m_modelId) = ATOMICPLG(pSrcAtom, m_modelId);
    ATOMICPLG(pDestAtom, m_flags) = ATOMICPLG(pSrcAtom, m_flags);
    return pDestAtom;
}

void *CVisibilityPlugins::AtomicDestructor(void *atom, RwInt32 offset, RwInt32 size)
{
    return atom;
}

void *CVisibilityPlugins::FrameConstructor(void *pFrame, RwInt32 offset, RwInt32 size)
{
    FRAMEPLG(pFrame, m_hierarchyId) = 0;
    return pFrame;
}

void *CVisibilityPlugins::FrameCopyConstructor(void *pDestFrame, const void *pSrcFrame, RwInt32 offset, RwInt32 size)
{
    FRAMEPLG(pDestFrame, m_hierarchyId) = FRAMEPLG(pSrcFrame, m_hierarchyId);
    return pDestFrame;
}

void *CVisibilityPlugins::FrameDestructor(void *pFrame, RwInt32 offset, RwInt32 size)
{
    return pFrame;
}

void *CVisibilityPlugins::ClumpConstructor(void *pClump, RwInt32 offset, RwInt32 size)
{
    CLUMPPLG(pClump, m_visibilityCB) = DefaultVisibilityCB;
    CLUMPPLG(pClump, m_alpha) = 255;
    return pClump;
}

void *CVisibilityPlugins::ClumpCopyConstructor(void *pDestClump, const void *pSrcClump, RwInt32 offset, RwInt32 size)
{
    CLUMPPLG(pDestClump, m_visibilityCB) = CLUMPPLG(pSrcClump, m_visibilityCB);
    return pDestClump;
}

void *CVisibilityPlugins::ClumpDestructor(void *pClump, RwInt32 offset, RwInt32 size)
{
    return pClump;
}

RwBool CVisibilityPlugins::PluginAttach()
{
    ms_atomicPluginOffset = RpAtomicRegisterPlugin(sizeof(AtomicVisibilityPlugin), rwID_VISIBILITYATOMIC,
                                                   AtomicConstructor, AtomicDestructor, AtomicCopyConstructor);

    ms_framePluginOffset = RwFrameRegisterPlugin(sizeof(FrameVisibilityPlugin), rwID_VISIBILITYFRAME, FrameConstructor,
                                                 FrameDestructor, FrameCopyConstructor);

    ms_clumpPluginOffset = RpClumpRegisterPlugin(sizeof(ClumpVisibilityPlugin), rwID_VISIBILITYCLUMP, ClumpConstructor,
                                                 ClumpDestructor, ClumpCopyConstructor);

    return (ms_atomicPluginOffset != -1 && ms_clumpPluginOffset != -1);
}

void CVisibilityPlugins::Initialise()
{
    m_alphaList.Init(20);
    m_alphaList.GetFirst()->item.dist = 0.0f;
    m_alphaList.GetLast()->item.dist = 100000000.0f;

    m_alphaBoatAtomicList.Init(20);
    m_alphaBoatAtomicList.GetFirst()->item.dist = 0.0f;
    m_alphaBoatAtomicList.GetLast()->item.dist = 100000000.0f;

    // #5741: PC held 200 entities here. With #5729's Draw Distance above 1.8 several hundred fade at once in a street,
    // and a full list made InsertEntityIntoSortedList fail: a vehicle was then drawn in RenderEverythingBarRoads' loop
    // at its alpha test reference of 140, not RenderEntity's 100, which took out its windows (and the translucent parts
    // of whatever else didn't fit). Every entity this list takes comes from the render lists, so it holds as many as
    // they do, and PC's 200 more for the draw-last ones
    m_alphaEntityList.Init(MAX_VISIBLE_ENTITY_PTRS + MAX_VISIBLE_LOD_PTRS + 200);
    m_alphaEntityList.GetFirst()->item.dist = 0.0f;
    m_alphaEntityList.GetLast()->item.dist = 100000000.0f;

    m_alphaUnderwaterEntityList.Init(100);
    m_alphaUnderwaterEntityList.GetFirst()->item.dist = 0.0f;
    m_alphaUnderwaterEntityList.GetLast()->item.dist = 100000000.0f;

    m_alphaReallyDrawLastList.Init(50);
    m_alphaReallyDrawLastList.GetFirst()->item.dist = 0.0f;
    m_alphaReallyDrawLastList.GetLast()->item.dist = 100000000.0f;

    ms_weaponPedsForPC.Init(100);
}

void CVisibilityPlugins::Shutdown()
{
    m_alphaList.Shutdown();
    m_alphaBoatAtomicList.Shutdown();
    m_alphaEntityList.Shutdown();
    m_alphaUnderwaterEntityList.Shutdown();
    m_alphaReallyDrawLastList.Shutdown();
    ms_weaponPedsForPC.Shutdown();
}

// Fix from SilentPatch (MIT, by Silent): weapons are visible through a vehicle window, and holding a weapon no longer
// lights other objects wrongly. The original draws every ped's weapon here, after the whole scene: a vehicle's windows,
// drawn with the vehicle (RenderOneNonRoad's RenderAlphaAtomics), had written their depth by then, so a weapon behind
// one was hidden. It also called each ped's SetupLighting without its RemoveLighting, so the last ped's lights stayed
// on for whatever was drawn next. Now CPed::Render draws the weapon with the ped, under the ped's own lighting, and
// this pass draws only the muzzle flashes, each ped's lighting set up and removed around its flash.
static void RenderOneWeapon(CPed *pPed, RwFrame *pWeaponFrame, bool bWeapon, bool bMuzzleFlash, bool bLHand)
{
    RwFrameUpdateObjects(pWeaponFrame);

    if (bWeapon)
    {
        // the flash atomic is only drawn by the flash pass
        pPed->ResetGunFlashAlpha();
        RpClumpRender(pPed->m_pWeaponClump);
    }

    if (bMuzzleFlash && pPed->m_pWeaponFlashFrame)
    {
        pPed->SetGunFlashAlpha(bLHand);

        RpAtomic *pFlashAtomic = (RpAtomic *)GetFirstObject(pPed->m_pWeaponFlashFrame);
        if (pFlashAtomic && (RpAtomicGetFlags(pFlashAtomic) & rpATOMICRENDER))
            RpAtomicRender(pFlashAtomic);
    }
}

void CVisibilityPlugins::RenderWeaponForPed(CPed *pPed, bool bWeapon, bool bMuzzleFlash)
{
    if (!pPed->m_pWeaponClump)
        return;

    int32 boneTag = pPed->GetWeapon()->GetWeaponType() == WEAPONTYPE_PARACHUTE ? BONETAG_SPINE1 : BONETAG_R_HAND;
    RpHAnimHierarchy *pHierarchy = GetAnimHierarchyFromSkinClump((RpClump *)pPed->m_pRwObject);
    RwFrame *pWeaponFrame = RpClumpGetFrame(pPed->m_pWeaponClump);
    RwMatrix *pWeaponMatrix = RwFrameGetMatrix(pWeaponFrame);

    *pWeaponMatrix = RpHAnimHierarchyGetMatrixArray(pHierarchy)[RpHAnimIDGetIndex(pHierarchy, boneTag)];

    if (pPed->GetWeapon()->GetWeaponType() == WEAPONTYPE_PARACHUTE)
    {
        RwV3d parachuteOffset = {0.1f, -0.15f, 0.0f};
        RwMatrixTranslate(pWeaponMatrix, &parachuteOffset, rwCOMBINEPRECONCAT);
        RwMatrixRotate(pWeaponMatrix, &CPedIK::YaxisIK, 90.0f, rwCOMBINEPRECONCAT);
    }

    RenderOneWeapon(pPed, pWeaponFrame, bWeapon, bMuzzleFlash, false);

    if (CWeaponInfo::GetWeaponInfo(pPed->GetWeapon()->GetWeaponType(), pPed->GetWeaponSkill())
            ->IsWeaponFlagSet(WEAPONINFO_TWIN_PISTOL))
    {
        *pWeaponMatrix = RpHAnimHierarchyGetMatrixArray(pHierarchy)[RpHAnimIDGetIndex(pHierarchy, BONETAG_L_HAND)];

        RwV3d axis = {1.0f, 0.0f, 0.0f};
        RwMatrixRotate(pWeaponMatrix, &axis, 180.0f, rwCOMBINEPRECONCAT);

        RwV3d trans = {0.04f, -0.05f, 0.0f};
        RwMatrixTranslate(pWeaponMatrix, &trans, rwCOMBINEPRECONCAT);

        RenderOneWeapon(pPed, pWeaponFrame, bWeapon, bMuzzleFlash, true);
    }

    if (bMuzzleFlash)
        pPed->ResetGunFlashAlpha();
}

void CVisibilityPlugins::RenderWeaponPedsForPC()
{
    RwRenderStateSet(rwRENDERSTATEZTESTENABLE, (void *)TRUE);
    RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void *)TRUE);
    RwRenderStateSet(rwRENDERSTATEFOGENABLE, (void *)TRUE);
    RwRenderStateSet(rwRENDERSTATESRCBLEND, (void *)rwBLENDSRCALPHA);
    RwRenderStateSet(rwRENDERSTATEDESTBLEND, (void *)rwBLENDINVSRCALPHA);

    RwRenderStateSet(rwRENDERSTATEALPHATESTFUNCTIONREF, (void *)20);

    for (CLink<CPed *> *pLink = ms_weaponPedsForPC.GetLast()->GetPrevious(); pLink != ms_weaponPedsForPC.GetFirst();
         pLink = pLink->GetPrevious())
    {
        CPed *pPed = pLink->item;
        if (!pPed || !pPed->m_pWeaponClump)
            continue;

        bool bResetLighting = pPed->SetupLighting();
        RenderWeaponForPed(pPed, false, true);
        pPed->RemoveLighting(bResetLighting);
    }
}

void CVisibilityPlugins::SetModelInfoIndex(RpAtomic *pAtomic, int32 index)
{
    ATOMICPLG(pAtomic, m_modelId) = index;
}

int32 CVisibilityPlugins::GetModelInfoIndex(RpAtomic *pAtomic)
{
    return ATOMICPLG(pAtomic, m_modelId);
}

CBaseModelInfo *CVisibilityPlugins::GetModelInfo(RpAtomic *pAtomic)
{
    // Accepted as the original's: RV, PC's own code excludes mobile's form
    // (maintainer, 2026-11-20, #3296; was FAKEMATCH #3324).
    // libGTASA's DWARF declares index int32 (line 651); the original reads the word and compares it as 16 bits
    // (`cmp ax, 0xffff`), sign-extending only for the array index, and an int32 is 13 bytes off (cl extends at the
    // load)
    int16 index = ATOMICPLG(pAtomic, m_modelId);
    if (index == -1)
        return NULL;

    return CModelInfo::GetModelInfo(index);
}

void CVisibilityPlugins::SetAtomicId(RpAtomic *pAtomic, int32 id)
{
    ATOMICPLG(pAtomic, m_flags) = id;
}

void CVisibilityPlugins::SetAtomicFlag(RpAtomic *pAtomic, uint16 flag)
{
    ATOMICPLG(pAtomic, m_flags) |= flag;
}

// libGTASA DWARF: VisibilityPlugins.cpp:678 (was setAtomicVisibilityFlagsCB, the label's name)
static RpAtomic *setClumpForAllAtomicsFlagCB(RpAtomic *pAtomic, void *data)
{
    CVisibilityPlugins::SetAtomicFlag(pAtomic, (uint32)(u_native)data);
    return pAtomic;
}

void CVisibilityPlugins::SetClumpForAllAtomicsFlag(RpClump *pClump, int32 id)
{
    RpClumpForAllAtomics(pClump, setClumpForAllAtomicsFlagCB, (void *)id);
}

void CVisibilityPlugins::ClearAtomicFlag(RpAtomic *pAtomic, uint16 flag)
{
    ATOMICPLG(pAtomic, m_flags) &= ~flag;
}

// libGTASA DWARF: VisibilityPlugins.cpp:702 (was clearAtomicVisibilityFlagsCB, the label's name)
static RpAtomic *clearClumpForAllAtomicsFlagCB(RpAtomic *pAtomic, void *data)
{
    CVisibilityPlugins::ClearAtomicFlag(pAtomic, (uint32)(u_native)data);
    return pAtomic;
}

void CVisibilityPlugins::ClearClumpForAllAtomicsFlag(RpClump *pClump, int32 id)
{
    RpClumpForAllAtomics(pClump, clearClumpForAllAtomicsFlagCB, (void *)id);
}

int32 CVisibilityPlugins::GetAtomicId(RpAtomic *pAtomic)
{
    return ATOMICPLG(pAtomic, m_flags);
}

void CVisibilityPlugins::SetUserValue(RpAtomic *pAtomic, uint16 value)
{
    ATOMICPLG(pAtomic, m_flags) = value;
}

uint16 CVisibilityPlugins::GetUserValue(RpAtomic *pAtomic)
{
    return ATOMICPLG(pAtomic, m_flags);
}

void CVisibilityPlugins::SetupVehicleVariables(RpClump *pClump)
{
    if (RwObjectGetType(pClump) != rpCLUMP)
        return;

    RwFrame *pCarFrame = RpClumpGetFrame(pClump);
    RwV3d result;

    gVehicleDistanceFromCamera = GetDistanceSquaredFromCamera(pCarFrame);

    RwV3dSub(&result, ms_pCameraPosn, RwMatrixGetPos(RwFrameGetMatrix(pCarFrame)));

    gAngleWithHorizontal = CMaths::ATan2(result.z, CMaths::Sqrt(result.x * result.x + result.y * result.y));
}

RpMaterial *SetAlphaCB(RpMaterial *pMaterial, void *pData)
{
    RpMaterialGetColor(pMaterial)->alpha = (RwUInt8)(uint32)(u_native)pData;
    return pMaterial;
}

RpAtomic *CVisibilityPlugins::RenderWheelAtomicCB(RpAtomic *pAtomic)
{
    AtomicDefaultRenderCallBack(pAtomic);
    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderObjNormalAtomic(RpAtomic *pAtomic)
{
    RwMatrix *pAtomMatrix = RwFrameGetLTM(RpAtomicGetFrame(pAtomic));
    RwV3d result;
    float len;

    RwV3dSub(&result, RwMatrixGetPos(pAtomMatrix), ms_pCameraPosn);

    len = RwV3dLength(&result);

    // Line 820's columns put the dot product test first (LLVM swaps the two tests).
    float dotProduct = RwV3dDotProduct(&result, RwMatrixGetUp(pAtomMatrix));
    if (dotProduct < -0.3f * len && len > 8.0f)
        return pAtomic;

    AtomicDefaultRenderCallBack(pAtomic);
    return pAtomic;
}

// PC's: Android's fades with a shader's alpha modulation, and this lowers the materials' alpha around the render
void CVisibilityPlugins::RenderAtomicWithAlpha(RpAtomic *pAtomic, int32 alpha)
{
#if defined(PLATFORM_VITA)
    /* opaque alpha changes no material: skip the material walk and
       geometry-flag toggle entirely (same draw, same state) */
    if (alpha >= 255) {
        VitaTraceAdd(VT_ALPHA_OPAQUE_BYPASS, 1);
        AtomicDefaultRenderCallBack(pAtomic);
        return;
    }
#endif
    uint8 materialAlphas[152];
    RpGeometry *pGeometry = RpAtomicGetGeometry(pAtomic);
    uint32 oldFlags = RpGeometryGetFlags(pGeometry);
    int32 i;

    RpGeometrySetFlags(pGeometry, oldFlags | rpGEOMETRYMODULATEMATERIALCOLOR);

    for (i = 0; i < RpGeometryGetNumMaterials(pGeometry); i++)
    {
        RwRGBA *pColor = (RwRGBA *)RpMaterialGetColor(RpGeometryGetMaterial(pGeometry, i));
        materialAlphas[i] = pColor->alpha;
        if (pColor->alpha > alpha)
            pColor->alpha = alpha;
    }

    AtomicDefaultRenderCallBack(pAtomic);

    while (i--)
        ((RwRGBA *)RpMaterialGetColor(RpGeometryGetMaterial(pGeometry, i)))->alpha = materialAlphas[i];

    RpGeometrySetFlags(pGeometry, oldFlags);
}

// PC's has no GetFadeDistMult
int32 CVisibilityPlugins::CalculateFadingAtomicAlpha(CBaseModelInfo *pModelInfo, CEntity *pEntity, float dist)
{
    float fadeDist = 20.0f;
    float lodDist = CMaths::Min(pModelInfo->GetLodDistance(),
                                CRenderer::ms_fFarClipPlane + pModelInfo->GetColModel().GetBoundRadius());
    float ratio;  // at function level, as libGTASA's DWARF (852; no row: no initialiser)

    if (!pEntity->GetLod())
    {
        float lodDistUnscaled = CMaths::Min(pModelInfo->GetLodDistanceUnscaled(), lodDist);
        if (lodDistUnscaled > 150.0f)
            fadeDist = lodDistUnscaled / 15.0f + 10.0f;

        if (pEntity->m_nFlags.bIsBIGBuilding)
            lodDist *= CRenderer::GetLowLodDistanceScale();
    }
    // #5734: the range CRenderer::SetupMapEntityVisibility draws to, which DrawDistanceToFog (#5729) takes further out.
    // PC's own range here put an entity drawn past it below 0: the int alpha then wrapped round in the material colour's
    // 8 bits (RenderAtomicWithAlpha), so a rock or a hillside drawn over its LOD went from see-through to solid and back
    // as the camera moved, and looked like its lighting changing. Without DrawDistanceToFog it's PC's range
    lodDist = CRenderer::GetMapEntityDrawDistance(pEntity, pModelInfo, lodDist);

    ratio = (lodDist + 20.0f - dist) / fadeDist;
    if (ratio > 1.0f)
        ratio = 1.0f;

    return ratio * pModelInfo->GetAlpha();
}

void CVisibilityPlugins::SetupRenderFadingAtomic(CBaseModelInfo *pModelInfo, int32 alpha)
{
    if (pModelInfo->GetDrawAdditive())
        RwRenderStateSet(rwRENDERSTATEDESTBLEND, (void *)rwBLENDONE);
}

void CVisibilityPlugins::ResetRenderFadingAtomic(CBaseModelInfo *pModelInfo)
{
    if (pModelInfo->GetDrawAdditive())
        RwRenderStateSet(rwRENDERSTATEDESTBLEND, (void *)rwBLENDINVSRCALPHA);
}

void CVisibilityPlugins::RenderFadingAtomic(CBaseModelInfo *pModelInfo, RpAtomic *pAtomic, int32 alpha)
{
    SetupRenderFadingAtomic(pModelInfo, alpha);
    RenderAtomicWithAlpha(pAtomic, alpha);
    ResetRenderFadingAtomic(pModelInfo);
}

RpAtomic *CVisibilityPlugins::RenderAtomicWithAlphaCB(RpAtomic *pAtomic, void *pAlpha)
{
    if (!(RpAtomicGetFlags(pAtomic) & rpATOMICRENDER))
        return pAtomic;

    RenderAtomicWithAlpha(pAtomic, *(int32 *)pAlpha);
    return pAtomic;
}

void CVisibilityPlugins::RenderFadingClump(CBaseModelInfo *pModelInfo, RpClump *pClump, int32 alpha)
{
    SetupRenderFadingAtomic(pModelInfo, alpha);
    RpClumpForAllAtomics(pClump, RenderAtomicWithAlphaCB, &alpha);
    ResetRenderFadingAtomic(pModelInfo);
}

RpAtomic *CVisibilityPlugins::RenderVehicleReallyLowDetailCB(RpAtomic *pAtomic)
{
    if (gVehicleDistanceFromCamera >= ms_vehicleLod0Dist)
    {
        SetAtomicFlag(pAtomic, VEHICLE_ATOMIC_PIPE_NO_EXTRA_PASSES_LOD);

        uint32 alpha = GetClumpAlpha(RpAtomicGetClump(pAtomic));

        if (alpha == 255)
            AtomicDefaultRenderCallBack(pAtomic);
        else
            RenderAtomicWithAlpha(pAtomic, alpha);
    }

    return pAtomic;
}

float CVisibilityPlugins::GetDotProductWithCameraVector(RwMatrix *pMatrix, RwMatrix *pCarMatrix, uint32 atomicId)
{
    RwV3d result;
    float dotProduct;
    float dotProduct2;

    RwV3dSub(&result, RwMatrixGetPos(pMatrix), ms_pCameraPosn);

    if (atomicId & (VEHICLE_ATOMIC_FRONT | VEHICLE_ATOMIC_REAR))
        dotProduct = RwV3dDotProduct(&result, RwMatrixGetUp(pCarMatrix));
    else if (atomicId & (VEHICLE_ATOMIC_LEFT | VEHICLE_ATOMIC_RIGHT))
        dotProduct = RwV3dDotProduct(&result, RwMatrixGetRight(pCarMatrix));
    else
        dotProduct = 0.0f;

    if (atomicId & (VEHICLE_ATOMIC_REAR | VEHICLE_ATOMIC_LEFT))
        dotProduct = -dotProduct;

    const float tailgatMul = 2.5f;
    const float doorsMul = 0.25f;

    if (atomicId & VEHICLE_ATOMIC_TOP)
    {
        if (atomicId & (VEHICLE_ATOMIC_REARDOOR | VEHICLE_ATOMIC_FRONTDOOR))
            dotProduct += doorsMul * RwV3dDotProduct(&result, RwMatrixGetAt(pCarMatrix));
        else
            dotProduct += tailgatMul * RwV3dDotProduct(&result, RwMatrixGetAt(pCarMatrix));
    }

    if (atomicId & (VEHICLE_ATOMIC_REARDOOR | VEHICLE_ATOMIC_FRONTDOOR))
    {
        if (atomicId & VEHICLE_ATOMIC_REARDOOR)
            dotProduct2 = -RwV3dDotProduct(&result, RwMatrixGetUp(pCarMatrix));
        else if (atomicId & VEHICLE_ATOMIC_FRONTDOOR)
            dotProduct2 = RwV3dDotProduct(&result, RwMatrixGetUp(pCarMatrix));

        if (dotProduct < 0.0f && dotProduct2 < 0.0f)
            dotProduct += dotProduct2;

        if (dotProduct > 0.0f && dotProduct2 > 0.0f)
            dotProduct += dotProduct2;
    }

    return dotProduct;
}

RpAtomic *CVisibilityPlugins::RenderVehicleHiDetailCB(RpAtomic *pAtomic)
{
    if (gVehicleDistanceFromCamera < ms_vehicleLod0Dist)
    {
        RenderVehicleCB_ControlRenderMultiPassLOD(pAtomic, gVehicleDistanceFromCamera);

        RwFrame *pCarFrame = RpClumpGetFrame(RpAtomicGetClump(pAtomic));
        int32 atomicId = GetAtomicId(pAtomic);

        if (gVehicleDistanceFromCamera > ms_cullCompsDist && !(atomicId & VEHICLE_ATOMIC_DONTCULL) &&
            gAngleWithHorizontal < 0.2f)
        {
            RwMatrix *pMatrix = RwFrameGetLTM(RpAtomicGetFrame(pAtomic));
            float dotProduct = GetDotProductWithCameraVector(pMatrix, RwFrameGetLTM(pCarFrame), atomicId);

            if (dotProduct > 0.0f && ((atomicId & VEHICLE_ATOMIC_FLAT) || dotProduct * dotProduct > gVehicleDistanceFromCamera * 0.1f))
                return pAtomic;
        }

        AtomicDefaultRenderCallBack(pAtomic);
    }

    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderVehicleHiDetailAlphaCB(RpAtomic *pAtomic)
{
    if (gVehicleDistanceFromCamera < ms_vehicleLod0Dist)
    {
        RenderVehicleCB_ControlRenderMultiPassLOD(pAtomic, gVehicleDistanceFromCamera);

        RpClump *pClump = RpAtomicGetClump(pAtomic);
        RwFrame *pCarFrame = RpClumpGetFrame(pClump);
        RwFrame *pFrame = RpAtomicGetFrame(pAtomic);

        RwMatrix *pMatrix = RwFrameGetLTM(pFrame);
        int32 atomicId = GetAtomicId(pAtomic);
        float dotProduct = GetDotProductWithCameraVector(pMatrix, RwFrameGetLTM(pCarFrame), atomicId);

        if (gVehicleDistanceFromCamera > ms_cullCompsDist && !(atomicId & VEHICLE_ATOMIC_DONTCULL) &&
            gAngleWithHorizontal < 0.2f && dotProduct > 0.0f)
        {
            if ((atomicId & VEHICLE_ATOMIC_FLAT) || dotProduct * dotProduct > gVehicleDistanceFromCamera * 0.1f)
            {
                return pAtomic;
            }
        }

#if defined(PLATFORM_VITA)
        /* build 95 vehsplit: vehicle alpha 255 and no fade (the
           fading path never reaches this callback): opaque body
           meshes draw now in the opaque phase, only alpha/glass
           meshes stay in the sorted alpha list, same order */
        if (GetClumpAlpha(pClump) == 255 &&
            GetPipelineID(pAtomic) == CUSTOM_CAR_ENVMAP_PIPE_ID &&
            VitaVehSplitMark(pAtomic))
        {
            VitaTraceAdd(VT_VEH_SPLIT_ATOMIC, 1);
            VitaVehMeshFilter = 1;
            AtomicDefaultRenderCallBack(pAtomic);
            VitaVehMeshFilter = 0;
        }
#endif
        if (atomicId & VEHICLE_ATOMIC_ALPHA)
        {
            if (!InsertAtomicIntoSortedList(pAtomic, gVehicleDistanceFromCamera - 0.0001f))
                RenderAtomic(pAtomic, 0.0f);
        }
        else
        {
            if (!InsertAtomicIntoSortedList(pAtomic, gVehicleDistanceFromCamera + dotProduct))
                RenderAtomic(pAtomic, 0.0f);
        }
    }

    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderHeliRotorAlphaCB(RpAtomic *pAtomic)
{
    if (gVehicleDistanceFromCamera < ms_bigVehicleLod0Dist)
    {
        RpClump *pClump = RpAtomicGetClump(pAtomic);
        RwFrame *pCarFrame = RpClumpGetFrame(pClump);
        RwV3d result;
        float dotProduct;
        RwFrame *pFrame = RpAtomicGetFrame(pAtomic);
        RwMatrix *pMatrix = RwFrameGetLTM(pFrame);
        RwMatrix *pCarMatrix = RwFrameGetLTM(pCarFrame);

        RwV3dSub(&result, RwMatrixGetPos(pMatrix), ms_pCameraPosn);
        dotProduct = RwV3dDotProduct(&result, RwMatrixGetAt(pCarMatrix));

        if (!InsertAtomicIntoSortedList(pAtomic, gVehicleDistanceFromCamera + dotProduct * 20.0f))
            AtomicDefaultRenderCallBack(pAtomic);
    }

    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderHeliTailRotorAlphaCB(RpAtomic *pAtomic)
{
    if (gVehicleDistanceFromCamera < ms_vehicleLod0Dist)
    {
        RpClump *pClump = RpAtomicGetClump(pAtomic);
        RwFrame *pCarFrame = RpClumpGetFrame(pClump);
        RwV3d result;
        float dotProduct;
        RwFrame *pFrame = RpAtomicGetFrame(pAtomic);
        RwMatrix *pMatrix = RwFrameGetLTM(pFrame);
        RwMatrix *pCarMatrix = RwFrameGetLTM(pCarFrame);

        RwV3dSub(&result, RwMatrixGetPos(pMatrix), ms_pCameraPosn);
        dotProduct = -RwV3dDotProduct(&result, RwMatrixGetRight(pCarMatrix)) -
                    RwV3dDotProduct(&result, RwMatrixGetUp(pCarMatrix));

        if (!InsertAtomicIntoSortedList(pAtomic, gVehicleDistanceFromCamera + dotProduct))
            AtomicDefaultRenderCallBack(pAtomic);
    }

    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderTrainHiDetailCB(RpAtomic *pAtomic)
{
    if (gVehicleDistanceFromCamera < ms_bigVehicleLod0Dist)
    {
        RenderVehicleCB_ControlRenderMultiPassLOD(pAtomic, gVehicleDistanceFromCamera);

        RwFrame *pCarFrame = RpClumpGetFrame(RpAtomicGetClump(pAtomic));
        int32 atomicId = GetAtomicId(pAtomic);

        if (gVehicleDistanceFromCamera > ms_cullCompsDist && !(atomicId & VEHICLE_ATOMIC_DONTCULL) &&
            gAngleWithHorizontal < 0.2f)
        {
            RwMatrix *pMatrix = RwFrameGetLTM(RpAtomicGetFrame(pAtomic));
            float dotProduct = GetDotProductWithCameraVector(pMatrix, RwFrameGetLTM(pCarFrame), atomicId);

            if (dotProduct > 0.0f && ((atomicId & VEHICLE_ATOMIC_FLAT) || dotProduct * dotProduct > gVehicleDistanceFromCamera * 0.1f))
                return pAtomic;
        }

        AtomicDefaultRenderCallBack(pAtomic);
    }

    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderTrainHiDetailAlphaCB(RpAtomic *pAtomic)
{
    if (gVehicleDistanceFromCamera < ms_bigVehicleLod0Dist)
    {
        RenderVehicleCB_ControlRenderMultiPassLOD(pAtomic, gVehicleDistanceFromCamera);

        RpClump *pClump = RpAtomicGetClump(pAtomic);
        RwFrame *pCarFrame = RpClumpGetFrame(pClump);
        RwFrame *pFrame = RpAtomicGetFrame(pAtomic);

        RwMatrix *pMatrix = RwFrameGetLTM(pFrame);
        int32 atomicId = GetAtomicId(pAtomic);
        float dotProduct = GetDotProductWithCameraVector(pMatrix, RwFrameGetLTM(pCarFrame), atomicId);

        if (gVehicleDistanceFromCamera > ms_cullCompsDist && !(atomicId & VEHICLE_ATOMIC_DONTCULL) &&
            gAngleWithHorizontal < 0.2f && dotProduct > 0.0f)
        {
            if ((atomicId & VEHICLE_ATOMIC_FLAT) || dotProduct * dotProduct > gVehicleDistanceFromCamera * 0.1f)
                return pAtomic;
        }

        if (atomicId & VEHICLE_ATOMIC_ALPHA)
        {
            if (!InsertAtomicIntoSortedList(pAtomic, gVehicleDistanceFromCamera))
                AtomicDefaultRenderCallBack(pAtomic);
        }
        else
        {
            if (!InsertAtomicIntoSortedList(pAtomic, gVehicleDistanceFromCamera + dotProduct))
                AtomicDefaultRenderCallBack(pAtomic);
        }
    }

    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderVehicleReallyLowDetailCB_BigVehicle(RpAtomic *pAtomic)
{
    if (gVehicleDistanceFromCamera >= ms_bigVehicleLod0Dist)
        AtomicDefaultRenderCallBack(pAtomic);

    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderVehicleHiDetailCB_BigVehicle(RpAtomic *pAtomic)
{
    if (gVehicleDistanceFromCamera < ms_bigVehicleLod0Dist)
    {
        RenderVehicleCB_ControlRenderMultiPassLOD(pAtomic, gVehicleDistanceFromCamera);

        RpClump *pClump = RpAtomicGetClump(pAtomic);
        RwFrame *pCarFrame = RpClumpGetFrame(pClump);

        if (gVehicleDistanceFromCamera > ms_cullBigCompsDist && !(GetAtomicId(pAtomic) & VEHICLE_ATOMIC_DONTCULL) &&
            gAngleWithHorizontal < 0.2f)
        {
            RwMatrix *pMatrix = RwFrameGetLTM(RpAtomicGetFrame(pAtomic));

            if (GetDotProductWithCameraVector(pMatrix, RwFrameGetLTM(pCarFrame), GetAtomicId(pAtomic)) > 0.0f)
                return pAtomic;
        }

        AtomicDefaultRenderCallBack(pAtomic);
    }

    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderVehicleHiDetailAlphaCB_BigVehicle(RpAtomic *pAtomic)
{
    if (gVehicleDistanceFromCamera < ms_bigVehicleLod0Dist)
    {
        RenderVehicleCB_ControlRenderMultiPassLOD(pAtomic, gVehicleDistanceFromCamera);

        RpClump *pClump = RpAtomicGetClump(pAtomic);
        RwFrame *pCarFrame = RpClumpGetFrame(pClump);
        RwFrame *pFrame = RpAtomicGetFrame(pAtomic);

        RwMatrix *pMatrix = RwFrameGetLTM(pFrame);
        int32 atomicId = GetAtomicId(pAtomic);
        float dotProduct = GetDotProductWithCameraVector(pMatrix, RwFrameGetLTM(pCarFrame), atomicId);

        if (gVehicleDistanceFromCamera > ms_cullBigCompsDist && !(atomicId & VEHICLE_ATOMIC_DONTCULL) &&
            gAngleWithHorizontal < 0.2f && dotProduct > 0.0f)
        {
            if ((atomicId & VEHICLE_ATOMIC_FLAT) || dotProduct * dotProduct > gVehicleDistanceFromCamera * 0.1f)
                return pAtomic;
        }

        if (atomicId & VEHICLE_ATOMIC_ALPHA)
        {
            if (!InsertAtomicIntoSortedList(pAtomic, gVehicleDistanceFromCamera - 0.0001f))
                AtomicDefaultRenderCallBack(pAtomic);
        }
        else
        {
            if (!InsertAtomicIntoSortedList(pAtomic, gVehicleDistanceFromCamera + dotProduct))
                AtomicDefaultRenderCallBack(pAtomic);
        }
    }

    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderVehicleLoDetailCB_Boat(RpAtomic *pAtomic)
{
    if (gVehicleDistanceFromCamera >= ms_vehicleLod0Dist)
    {
        SetAtomicFlag(pAtomic, VEHICLE_ATOMIC_PIPE_NO_EXTRA_PASSES_LOD);

        RpClump *pClump = RpAtomicGetClump(pAtomic);
        uint32 alpha = GetClumpAlpha(pClump);

        if (alpha == 255)
            AtomicDefaultRenderCallBack(pAtomic);
        else
            RenderAtomicWithAlpha(pAtomic, alpha);
    }

    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderVehicleHiDetailCB_Boat(RpAtomic *pAtomic)
{
    if (gVehicleDistanceFromCamera < ms_vehicleLod0Dist)
    {
        RenderVehicleCB_ControlRenderMultiPassLOD(pAtomic, gVehicleDistanceFromCamera);

        AtomicDefaultRenderCallBack(pAtomic);
    }

    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderVehicleHiDetailAlphaCB_Boat(RpAtomic *pAtomic)
{
    if (gVehicleDistanceFromCamera < ms_vehicleLod0Dist)
    {
        RenderVehicleCB_ControlRenderMultiPassLOD(pAtomic, gVehicleDistanceFromCamera);

        if (GetAtomicId(pAtomic) & VEHICLE_ATOMIC_ALPHA)
        {
            if (!InsertAtomicIntoBoatSortedList(pAtomic, gVehicleDistanceFromCamera))
                AtomicDefaultRenderCallBack(pAtomic);
        }
        else
        {
            AtomicDefaultRenderCallBack(pAtomic);
        }
    }

    return pAtomic;
}

RpMaterial *SetTextureCB(RpMaterial *pMaterial, void *pData)
{
    RpMaterialSetTexture(pMaterial, (RwTexture *)pData);
    return pMaterial;
}

RpAtomic *CVisibilityPlugins::RenderPlayerCB(RpAtomic *pAtomic)
{
    RwTexture *pTexture = CWorld::Players[0].m_pSkinTexture;
    if (pTexture)
        RpGeometryForAllMaterials(RpAtomicGetGeometry(pAtomic), SetTextureCB, pTexture);

    AtomicDefaultRenderCallBack(pAtomic);
    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderPedCB(RpAtomic *pAtomic)
{
    RpClump *pClump = RpAtomicGetClump(pAtomic);
    float len = GetDistanceSquaredFromCamera(RpClumpGetFrame(pClump));

    if (len < ms_pedLodDist)
    {
        uint32 alpha = GetClumpAlpha(pClump);

        if (alpha == 255)
            AtomicDefaultRenderCallBack(pAtomic);
        else
            RenderAtomicWithAlpha(pAtomic, alpha);
    }

    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderFadingClumpCB(RpAtomic *pAtomic)
{
    RpClump *pClump = RpAtomicGetClump(pAtomic);
    uint32 alpha = GetClumpAlpha(pClump);

    if (alpha == 255)
        AtomicDefaultRenderCallBack(pAtomic);
    else
        RenderAtomicWithAlpha(pAtomic, alpha);

    return pAtomic;
}

RpAtomic *CVisibilityPlugins::RenderWeaponCB(RpAtomic *pAtomic)
{
    RpClump *pClump = RpAtomicGetClump(pAtomic);
    CClumpModelInfo *pModelInfo = GetClumpModelInfo(pClump);
    float len = GetDistanceSquaredFromCamera(RpClumpGetFrame(pClump));
    float lodDist = pModelInfo->GetLodDistance();

    if (len < lodDist * lodDist)
        AtomicDefaultRenderCallBack(pAtomic);

    return pAtomic;
}

void CVisibilityPlugins::SetAtomicRenderCallback(RpAtomic *pAtomic, RpAtomicCallBackRender renderCB)
{
    if (renderCB == NULL)
        renderCB = AtomicDefaultRenderCallBack;

    RpAtomicSetRenderCallBack(pAtomic, renderCB);
}

void CVisibilityPlugins::SetRenderWareCamera(RwCamera *pCamera)
{
    ms_pCamera = pCamera;
    ms_pCameraPosn = RwMatrixGetPos(RwFrameGetMatrix(RwCameraGetFrame(pCamera)));

    ms_cullCompsDist = SQR(TheCamera.LODDistMultiplier * 20.0f);
    ms_cullBigCompsDist = SQR(TheCamera.LODDistMultiplier * 50.0f);

    ms_vehicleLod0RenderMultiPassDist = 2.0f * SQR(TheCamera.GenerationDistMultiplier * 45.0f);
    ms_vehicleLod0Dist = 2.0f * SQR(TheCamera.GenerationDistMultiplier * 70.0f);
    ms_vehicleLod1Dist = 2.0f * SQR(TheCamera.GenerationDistMultiplier * 150.0f);
    ms_bigVehicleLod0Dist = 2.0f * SQR(TheCamera.GenerationDistMultiplier * 150.0f);

    ms_pedLodDist = 2.0f * SQR(TheCamera.LODDistMultiplier * 60.0f);
    ms_pedFadeDist = 2.0f * SQR(TheCamera.LODDistMultiplier * 70.0f);
}

RwBool CVisibilityPlugins::IsAtomicVisible(RpAtomic *pAtomic)
{
    RwSphere sphere;
    sphere = *RpAtomicGetBoundingSphere(pAtomic);
    RwV3dTransformPoints(&sphere.center, &sphere.center, 1, RwFrameGetMatrix(RpAtomicGetFrame(pAtomic)));
    return RwCameraFrustumTestSphere(ms_pCamera, &sphere) != rwSPHEREOUTSIDE;
}

void CVisibilityPlugins::SetFrameHierarchyId(RwFrame *pFrame, s_native value)
{
    FRAMEPLG(pFrame, m_hierarchyId) = value;
}

s_native CVisibilityPlugins::GetFrameHierarchyId(RwFrame *pFrame)
{
    return FRAMEPLG(pFrame, m_hierarchyId);
}

RwBool CVisibilityPlugins::DefaultVisibilityCB(RpClump *pClump)
{
    return TRUE;
}

RwBool CVisibilityPlugins::FrustumSphereCB(RpClump *pClump)
{
    RwSphere sphere;
    RwFrame *pFrame = RpClumpGetFrame(pClump);
    CClumpModelInfo *pModel = (CClumpModelInfo *)GetFrameHierarchyId(pFrame);

    sphere.radius = pModel->GetColModel().GetBoundRadius();
    sphere.center.x = (pModel->GetColModel().GetBoundOffset()).x;
    sphere.center.y = pModel->GetColModel().GetBoundSphere().m_vecCentre.y;
    sphere.center.z = pModel->GetColModel().GetBoundSphere().m_vecCentre.z;

    RwV3dTransformPoints(&sphere.center, &sphere.center, 1, RwFrameGetLTM(pFrame));

    return (RwCameraFrustumTestSphere(ms_pCamera, &sphere) != rwSPHEREOUTSIDE);
}

RwBool CVisibilityPlugins::VehicleVisibilityCB(RpClump *pClump)
{
    if (GetDistanceSquaredFromCamera(RpClumpGetFrame(pClump)) > ms_vehicleLod1Dist)
        return FALSE;

    return FrustumSphereCB(pClump);
}

RwBool CVisibilityPlugins::VehicleVisibilityCB_BigVehicle(RpClump *pClump)
{
    return FrustumSphereCB(pClump);
}

void CVisibilityPlugins::SetClumpModelInfo(RpClump *pClump, CClumpModelInfo *pModelInfo)
{
    SetFrameHierarchyId(RpClumpGetFrame(pClump), (s_native)pModelInfo);

    if (pModelInfo->GetModelType() == MI_TYPE_VEHICLE)
    {
        int32 type = ((CVehicleModelInfo *)pModelInfo)->GetVehicleClass();

        if (type == VEHICLE_TYPE_TRAIN || type == VEHICLE_TYPE_FAKE_PLANE)
            CLUMPPLG(pClump, m_visibilityCB) = VehicleVisibilityCB_BigVehicle;
        else
            CLUMPPLG(pClump, m_visibilityCB) = VehicleVisibilityCB;
    }
}

CClumpModelInfo *CVisibilityPlugins::GetClumpModelInfo(RpClump *pClump)
{
    return (CClumpModelInfo *)GetFrameHierarchyId(RpClumpGetFrame(pClump));
}

RwBool CVisibilityPlugins::IsClumpVisible(RpClump *pClump)
{
    return CLUMPPLG(pClump, m_visibilityCB)(pClump);
}

void CVisibilityPlugins::SetClumpAlpha(RpClump *pClump, int32 alpha)
{
    CLUMPPLG(pClump, m_alpha) = alpha;
}

int32 CVisibilityPlugins::GetClumpAlpha(RpClump *pClump)
{
    return CLUMPPLG(pClump, m_alpha);
}

void CVisibilityPlugins::InitAlphaAtomicList()
{
    m_alphaList.Clear();
#if defined(PLATFORM_VITA)
    s_vitaVehSplitCount = 0;
#endif
}

void CVisibilityPlugins::InitAlphaEntityList()
{
    m_alphaEntityList.Clear();
    m_alphaBoatAtomicList.Clear();
    m_alphaUnderwaterEntityList.Clear();
    m_alphaReallyDrawLastList.Clear();
}

Bool8 CVisibilityPlugins::InsertAtomicIntoSortedList(RpAtomic *pAtomic, float dist)
{
    AlphaObjectInfo info;
    info.pObj = pAtomic;
    info.RenderFn = RenderAtomic;
    info.dist = dist;

    return m_alphaList.InsertSorted(info) != NULL;
}

Bool8 CVisibilityPlugins::InsertAtomicIntoBoatSortedList(RpAtomic *pAtomic, float dist)
{
    AlphaObjectInfo info;
    info.pObj = pAtomic;
    info.RenderFn = RenderAtomic;
    info.dist = dist;

    return m_alphaBoatAtomicList.InsertSorted(info) != NULL;
}

Bool8 CVisibilityPlugins::InsertEntityIntoSortedList(CEntity *pEntity, float dist)
{
    AlphaObjectInfo info;
    info.pObj = pEntity;
    info.RenderFn = RenderEntity;
    info.dist = dist;

    if (pEntity->GetModelIndex() == MI_GRASSHOUSE)
    {
        if (InsertEntityIntoReallyDrawLastList(pEntity, dist))
            return true;
    }

    if (pEntity->m_nFlags.bUnderwater)
        return m_alphaUnderwaterEntityList.InsertSorted(info) != NULL;

    return m_alphaEntityList.InsertSorted(info) != NULL;
}

Bool8 CVisibilityPlugins::InsertEntityIntoUnderwaterList(CEntity *pEntity, float dist)
{
    AlphaObjectInfo info;
    info.pObj = pEntity;
    info.RenderFn = RenderEntity;
    info.dist = dist;

    return m_alphaUnderwaterEntityList.InsertSorted(info) != NULL;
}

Bool8 CVisibilityPlugins::InsertObjectIntoSortedList(void *pObj, float dist, RenderFunction fn)
{
    AlphaObjectInfo info;
    info.pObj = pObj;
    info.RenderFn = fn;
    info.dist = dist;

    return m_alphaEntityList.InsertSorted(info) != NULL;
}

Bool8 CVisibilityPlugins::InsertAtomicIntoReallyDrawLastList(RpAtomic *pAtomic, float dist)
{
    AlphaObjectInfo info;
    info.pObj = pAtomic;
    info.RenderFn = RenderAtomic;
    info.dist = dist;

    return m_alphaReallyDrawLastList.InsertSorted(info) != NULL;
}

Bool8 CVisibilityPlugins::InsertEntityIntoReallyDrawLastList(CEntity *pEntity, float dist)
{
    AlphaObjectInfo info;
    info.pObj = pEntity;
    info.RenderFn = RenderEntity;
    info.dist = dist;

    return m_alphaReallyDrawLastList.InsertSorted(info) != NULL;
}

#if defined(PLATFORM_VITA)
/* section 76: set while an alpha-list vehicle renders, so its glass
   (the alpha atomics deferred to m_alphaList) is timed apart from
   the body; opaque-pass vehicles are not counted here */
static int s_vitaInAlphaVehicle = 0;
#endif
void CVisibilityPlugins::RenderAlphaAtomics()
{
#if defined(PLATFORM_VITA)
    if (s_vitaInAlphaVehicle) {
        unsigned long long startUs = VitaPerfNowUs();
        RenderOrderedList(m_alphaList, VT_VEH_GLASS_N);
        VitaPerfAddUs(VP_VEH_GLASS, (unsigned int)(VitaPerfNowUs() - startUs));
        return;
    }
#endif
    RenderOrderedList(m_alphaList);
}

void CVisibilityPlugins::RenderBoatAlphaAtomics()
{
    RwRenderStateSet(rwRENDERSTATECULLMODE, (void *)rwCULLMODECULLNONE);
    RenderOrderedList(m_alphaBoatAtomicList, VT_TRANSP_FADING_N);
    RwRenderStateSet(rwRENDERSTATECULLMODE, (void *)rwCULLMODECULLBACK);
}

void CVisibilityPlugins::RenderAtomic(void *pObj, float dist)
{
#if defined(PLATFORM_VITA)
    if (VitaVehSplitTake((RpAtomic *)pObj))
    {
        VitaVehMeshFilter = 2;
        AtomicDefaultRenderCallBack((RpAtomic *)pObj);
        VitaVehMeshFilter = 0;
        return;
    }
#endif
    AtomicDefaultRenderCallBack((RpAtomic *)pObj);
}

void CVisibilityPlugins::RenderEntity(void *pObj, float dist)
{
    CBaseModelInfo *pModelInfo;
    CEntity *pEntity = (CEntity *)pObj;

    if (!pEntity->GetRwObject())
    {
#if defined(PLATFORM_VITA)
        VitaTraceAdd(VT_RENDER_FAIL_ALPHA_NULL, 1);
#endif
        return;
    }

    pModelInfo = CModelInfo::GetModelInfo(pEntity->GetModelIndex());
    if (pModelInfo->GetDontWriteZBuffer())
        RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void *)FALSE);

    if (pEntity->m_nFlags.bDistanceFade)
    {
        RwRenderStateSet(rwRENDERSTATEALPHATESTFUNCTIONREF, (void *)0);

        bool bResetColours;
        int32 alpha = CalculateFadingAtomicAlpha(pModelInfo, pEntity, dist);

#if defined(PLATFORM_VITA)
        /* section 73: cut transparent overdraw. A distance-fade entity
           whose fade alpha is already near-opaque gains nothing from
           the blended, double-sided fading pass (blend + cull-none on
           every triangle); draw it as cutout like the non-fading alpha
           path (alpha-test ref 100, per-model culling). One already
           invisible (alpha<=2, incl. negative past its LOD range) is
           not drawn at all instead of blending nothing over the scene.
           Additive models keep the fading pass (their blend differs). */
        if (!pModelInfo->GetDrawAdditive() && alpha <= 2)
        {
            VitaTraceAdd(VT_TRANSP_SKIPPED, 1);
            if (pModelInfo->GetDontWriteZBuffer())
                RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void *)TRUE);
            return;
        }
        if (!pModelInfo->GetDrawAdditive() && alpha >= 250)
        {
            VitaTraceAdd(VT_TRANSP_CUTOUT, 1);
            if (!CGame::currArea && !pModelInfo->GetDontWriteZBuffer())
                RwRenderStateSet(rwRENDERSTATEALPHATESTFUNCTIONREF, (void *)100);
            CRenderer::RenderOneNonRoad(pEntity);
            if (pModelInfo->GetDontWriteZBuffer())
                RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void *)TRUE);
            return;
        }
#endif

        pEntity->m_nFlags.bImBeingRendered = true;

        if (!pEntity->m_nFlags.bBackfaceCulled)
            RwRenderStateSet(rwRENDERSTATECULLMODE, (void *)rwCULLMODECULLNONE);

        bResetColours = pEntity->SetupLighting();

        if (RwObjectGetType(pEntity->GetRwObject()) == rpATOMIC)
            RenderFadingAtomic(pModelInfo, (RpAtomic *)pEntity->GetRwObject(), alpha);
        else
            RenderFadingClump(pModelInfo, (RpClump *)pEntity->GetRwObject(), alpha);

        pEntity->RemoveLighting(bResetColours);

        pEntity->m_nFlags.bImBeingRendered = false;

        if (!pEntity->m_nFlags.bBackfaceCulled)
            RwRenderStateSet(rwRENDERSTATECULLMODE, (void *)rwCULLMODECULLBACK);
    }
    else
    {
        if (!CGame::currArea && !pModelInfo->GetDontWriteZBuffer())
            RwRenderStateSet(rwRENDERSTATEALPHATESTFUNCTIONREF, (void *)100);
        else
            RwRenderStateSet(rwRENDERSTATEALPHATESTFUNCTIONREF, (void *)0);

        CRenderer::RenderOneNonRoad(pEntity);
    }

    if (pModelInfo->GetDontWriteZBuffer())
        RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void *)TRUE);
}

void CVisibilityPlugins::RenderOrderedList(CLinkList<AlphaObjectInfo> &list, int vitaCounter)
{
    CLink<AlphaObjectInfo> *pLink;
#if defined(PLATFORM_VITA)
    int vitaCount = 0;
#endif
    for (pLink = list.GetLast()->GetPrevious(); pLink != list.GetFirst();
         pLink = pLink->GetPrevious()) {
#if defined(PLATFORM_VITA)
        vitaCount++;
#endif
        pLink->item.RenderFn(pLink->item.pObj, pLink->item.dist);
    }
#if defined(PLATFORM_VITA)
    if (vitaCounter >= 0 && vitaCount)
        VitaTraceAdd(vitaCounter, vitaCount);
#else
    (void)vitaCounter;
#endif
}

void CVisibilityPlugins::RenderFadingEntities()
{
#if defined(PLATFORM_VITA)
    /* build 98 pack-melhorias:
       1) agrupamento draw-last REAL: entidades do bucket 2
          (bDrawLast/model-alpha, nao aditivas) trocam de slot entre
          si dentro de faixas de 8m de distancia, ordenadas por
          estado (assinatura + textura do 1o material, cache por
          modelo). Slots de veiculo/ped/fade/outros nao se movem,
          entao a ordem contra eles e preservada; dentro da faixa a
          ordem de distancia muda no maximo 8m e quase todo o bucket
          e praticamente opaco (medicao da 97: teto 0,764ms em LV).
       2) instrumentacao pesada amostrada 1/16: decomposicao DL/DF
          e tempos por entidade so no quadro amostrado; nos outros,
          so contagem de bucket (1 soma local por entidade). */
    /* build 99: agrupamento desligado (padrao) e instrumentacao
       pesada off (modo normal) = caminho barato, sem array de
       entradas nem classificacao/cache por entidade: so bucket por
       tipo/flag, cronometro por entidade e contadores, como na 96.
       Agrupamento ligado ou modo longo usam o caminho completo. */
    if (!VitaGroupDrawLastEnabled() && !VitaInstrSampled()) {
        int counts[5] = {0, 0, 0, 0, 0};
        static const int sections[5] = {VP_ALPHA_VEHICLE, VP_ALPHA_PED,
            VP_ALPHA_DRAWLAST_MODELALPHA, VP_ALPHA_DISTFADE, VP_ALPHA_OTHER};
        static const int counters[5] = {VT_ALPHA_VEHICLE_N, VT_ALPHA_PED_N,
            VT_ALPHA_DRAWLAST_MODELALPHA_N, VT_ALPHA_DISTFADE_N, VT_ALPHA_OTHER_N};
        for (CLink<AlphaObjectInfo> *pLink = m_alphaEntityList.GetLast()->GetPrevious();
             pLink != m_alphaEntityList.GetFirst(); pLink = pLink->GetPrevious()) {
            int bucket = 4;
            if (pLink->item.RenderFn == RenderEntity) {
                CEntity *pEntity = (CEntity *)pLink->item.pObj;
                if (pEntity->GetIsTypeVehicle())
                    bucket = 0;
                else if (pEntity->GetIsTypePed())
                    bucket = 1;
                else if (pEntity->m_nFlags.bDrawLast)
                    bucket = 2;
                else if (pEntity->m_nFlags.bDistanceFade)
                    bucket = 3;
                else {
                    CBaseModelInfo *pMI =
                        CModelInfo::GetModelInfo(pEntity->GetModelIndex());
                    if (pMI && pMI->GetAlpha() != MI_ALPHA_OPAQUE)
                        bucket = 2;
                }
            }
            counts[bucket]++;
            if (bucket == 0)
                s_vitaInAlphaVehicle = 1;
            unsigned long long startUs = VitaPerfNowUs();
            pLink->item.RenderFn(pLink->item.pObj, pLink->item.dist);
            VitaPerfAddUs(sections[bucket],
                          (unsigned int)(VitaPerfNowUs() - startUs));
            s_vitaInAlphaVehicle = 0;
        }
        int total = 0;
        for (int i = 0; i < 5; i++) {
            total += counts[i];
            if (counts[i])
                VitaTraceAdd(counters[i], counts[i]);
        }
        if (total)
            VitaTraceAdd(VT_TRANSP_FADING_N, total);
        RenderBoatAlphaAtomics();
        return;
    }
    {
        struct Entry {
            AlphaObjectInfo item;
            int bucket;
            unsigned int sig;
            const void *tex;
            bool groupable;
        };
        static Entry entries[2048];
        int n = 0;
        bool overflow = false;
        for (CLink<AlphaObjectInfo> *pLink = m_alphaEntityList.GetLast()->GetPrevious();
             pLink != m_alphaEntityList.GetFirst(); pLink = pLink->GetPrevious()) {
            if (n >= 2048) { overflow = true; break; }
            Entry &e = entries[n++];
            e.item = pLink->item;
            e.bucket = 4; e.sig = 0; e.tex = 0; e.groupable = false;
            if (e.item.RenderFn == RenderEntity) {
                CEntity *pEntity = (CEntity *)e.item.pObj;
                if (pEntity->GetIsTypeVehicle())
                    e.bucket = 0;
                else if (pEntity->GetIsTypePed())
                    e.bucket = 1;
                else {
                    CBaseModelInfo *pMI =
                        CModelInfo::GetModelInfo(pEntity->GetModelIndex());
                    if (pEntity->m_nFlags.bDrawLast ||
                        (pMI && pMI->GetAlpha() != MI_ALPHA_OPAQUE))
                        e.bucket = 2;
                    else if (pEntity->m_nFlags.bDistanceFade)
                        e.bucket = 3;
                    if (e.bucket == 2 && pMI && !pMI->GetDrawAdditive()) {
                        /* cache de estado por modelo, validado pelo
                           RwObject (textura do 1o material nao muda) */
                        struct DlCache { void *rwObj; const void *tex;
                                         unsigned int sig; };
                        static DlCache cache[20000];
                        int32 idx = pEntity->GetModelIndex();
                        void *rwObj = pEntity->GetRwObject();
                        if (idx >= 0 && idx < 20000 && rwObj) {
                            DlCache &c = cache[idx];
                            if (c.rwObj != rwObj) {
                                c.rwObj = rwObj; c.tex = 0;
                                if (RwObjectGetType((RwObject *)rwObj) == rpATOMIC) {
                                    RpGeometry *geom = RpAtomicGetGeometry(
                                        (RpAtomic *)rwObj);
                                    if (geom && RpGeometryGetNumMaterials(geom) > 0) {
                                        RpMaterial *mat =
                                            RpGeometryGetMaterial(geom, 0);
                                        if (mat) c.tex = mat->texture;
                                    }
                                }
                                c.sig = (pMI->GetDontWriteZBuffer() ? 2u : 0u) |
                                    ((unsigned int)(pMI->GetAlpha() >> 6) << 3);
                            }
                            e.tex = c.tex;
                            e.sig = c.sig |
                                (pEntity->m_nFlags.bBackfaceCulled ? 4u : 0u);
                            e.groupable = true;
                        }
                    }
                }
            }
        }
        if (overflow) {
            /* lista maior que o esperado: ordem original, sem agrupar */
            RenderOrderedList(m_alphaEntityList, VT_TRANSP_FADING_N);
            RenderBoatAlphaAtomics();
            return;
        }
        /* agrupar: faixas de 8m sobre a sequencia de slots elegiveis
           (build 99: so com o toggle AGRUPAR DRAW-LAST ligado) */
        if (VitaGroupDrawLastEnabled()) {
            int moved = 0, bands = 0;
            int i = 0;
            while (i < n) {
                if (!entries[i].groupable) { i++; continue; }
                /* coletar slots elegiveis da faixa */
                static int slots[2048];
                int m = 0;
                float bandDist = entries[i].item.dist;
                int j = i;
                while (j < n) {
                    if (entries[j].groupable) {
                        float dd = entries[j].item.dist - bandDist;
                        if (dd < 0) dd = -dd;
                        if (dd > 8.0f) break;
                        slots[m++] = j;
                    }
                    j++;
                }
                if (m >= 2) {
                    bands++;
                    static Entry before[2048];
                    for (int k = 0; k < m; k++) before[k] = entries[slots[k]];
                    /* insertion sort estavel por (sig, tex) */
                    for (int a = 1; a < m; a++) {
                        Entry cur = before[a];
                        int b = a - 1;
                        while (b >= 0 &&
                               (before[b].sig > cur.sig ||
                                (before[b].sig == cur.sig &&
                                 (uintptr_t)before[b].tex > (uintptr_t)cur.tex))) {
                            before[b + 1] = before[b];
                            b--;
                        }
                        before[b + 1] = cur;
                    }
                    for (int k = 0; k < m; k++) {
                        if (entries[slots[k]].item.pObj != before[k].item.pObj)
                            moved++;
                        entries[slots[k]] = before[k];
                    }
                }
                i = j > i ? j : i + 1;
            }
            if (moved) VitaTraceAdd(VT_DL_GROUP_MOVED, moved);
            if (bands) VitaTraceAdd(VT_DL_GROUP_BANDS, bands);
        }
        const bool sampled = VitaInstrSampled() != 0;
        if (sampled)
            VitaTraceAdd(VT_INSTR_SAMPLED_FRAMES, 1);
        int counts[5] = {0, 0, 0, 0, 0};
        unsigned int prevSig[5] = {0, 0, 0, 0, 0};
        const void *prevTex[5] = {0, 0, 0, 0, 0};
        float prevDist[5] = {0, 0, 0, 0, 0};
        bool prevValid[5] = {false, false, false, false, false};
        static const int sections[5] = {VP_ALPHA_VEHICLE, VP_ALPHA_PED,
            VP_ALPHA_DRAWLAST_MODELALPHA, VP_ALPHA_DISTFADE, VP_ALPHA_OTHER};
        static const int counters[5] = {VT_ALPHA_VEHICLE_N, VT_ALPHA_PED_N,
            VT_ALPHA_DRAWLAST_MODELALPHA_N, VT_ALPHA_DISTFADE_N, VT_ALPHA_OTHER_N};
        for (int idx = 0; idx < n; idx++) {
            Entry &e = entries[idx];
            int bucket = e.bucket;
            counts[bucket]++;
            if (sampled && (bucket == 2 || bucket == 3) &&
                e.item.RenderFn == RenderEntity) {
                CEntity *pEnt = (CEntity *)e.item.pObj;
                CBaseModelInfo *pMI =
                    CModelInfo::GetModelInfo(pEnt->GetModelIndex());
                if (pMI) {
                    const void *tex = e.tex;
                    unsigned int sig = e.sig;
                    int alpha;
                    if (bucket == 3) {
                        if (pEnt->GetRwObject() &&
                            RwObjectGetType(pEnt->GetRwObject()) == rpATOMIC) {
                            RpGeometry *geom = RpAtomicGetGeometry(
                                (RpAtomic *)pEnt->GetRwObject());
                            if (geom && RpGeometryGetNumMaterials(geom) > 0) {
                                RpMaterial *mat = RpGeometryGetMaterial(geom, 0);
                                if (mat) tex = mat->texture;
                            }
                        }
                        alpha = CalculateFadingAtomicAlpha(pMI, pEnt, e.item.dist);
                        sig = (pMI->GetDrawAdditive() ? 1u : 0u) |
                              (pMI->GetDontWriteZBuffer() ? 2u : 0u) |
                              (pEnt->m_nFlags.bBackfaceCulled ? 4u : 0u) |
                              ((unsigned int)(alpha >> 6) << 3);
                    } else {
                        alpha = pMI->GetAlpha();
                        if (pMI->GetDrawAdditive()) sig |= 1u;
                    }
                    int base = bucket == 2 ? VT_DL_STATE_CHANGES
                                           : VT_DF_STATE_CHANGES;
                    if (prevValid[bucket]) {
                        if (sig != prevSig[bucket] || tex != prevTex[bucket])
                            VitaTraceAdd(base, 1);
                        if (tex != prevTex[bucket])
                            VitaTraceAdd(base + 1, 1);
                        if (sig == prevSig[bucket] && tex == prevTex[bucket]) {
                            VitaTraceAdd(base + 2, 1);
                            float dd = e.item.dist - prevDist[bucket];
                            if (dd < 0) dd = -dd;
                            if (dd <= 8.0f)
                                VitaTraceAdd(base + 3, 1);
                        }
                    }
                    if (pMI->GetDrawAdditive()) VitaTraceAdd(base + 4, 1);
                    if (pMI->GetDontWriteZBuffer()) VitaTraceAdd(base + 5, 1);
                    if (!pEnt->m_nFlags.bBackfaceCulled)
                        VitaTraceAdd(base + 6, 1);
                    int bin = alpha < 64 ? 0 : alpha < 128 ? 1
                              : alpha < 192 ? 2 : alpha < 250 ? 3 : 4;
                    VitaTraceAdd(base + 7 + bin, 1);
                    prevSig[bucket] = sig;
                    prevTex[bucket] = tex;
                    prevDist[bucket] = e.item.dist;
                    prevValid[bucket] = true;
                }
            }
            if (bucket == 0) {
                s_vitaInAlphaVehicle = 1;
                if (sampled && e.item.RenderFn == RenderEntity &&
                    ((CEntity *)e.item.pObj)->m_nFlags.bDistanceFade)
                    VitaTraceAdd(VT_VEH_FADE_N, 1);
            }
            if (sampled) {
                unsigned long long startUs = VitaPerfNowUs();
                e.item.RenderFn(e.item.pObj, e.item.dist);
                VitaPerfAddUs(sections[bucket],
                              (unsigned int)(VitaPerfNowUs() - startUs));
            } else {
                e.item.RenderFn(e.item.pObj, e.item.dist);
            }
            s_vitaInAlphaVehicle = 0;
        }
        int total = 0;
        for (int i = 0; i < 5; i++) {
            total += counts[i];
            if (counts[i])
                VitaTraceAdd(counters[i], counts[i]);
        }
        if (total)
            VitaTraceAdd(VT_TRANSP_FADING_N, total);
    }
#else
    RenderOrderedList(m_alphaEntityList, VT_TRANSP_FADING_N);
#endif

    RenderBoatAlphaAtomics();
}

void CVisibilityPlugins::RenderFadingUnderwaterEntities()
{
    RenderOrderedList(m_alphaUnderwaterEntityList, VT_TRANSP_FADING_UNDER_N);
}

void CVisibilityPlugins::RenderReallyDrawLastObjects()
{
    RwRenderStateSet(rwRENDERSTATETEXTURERASTER, NULL);
    RwRenderStateSet(rwRENDERSTATEZTESTENABLE, (void *)TRUE);
    RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void *)TRUE);
    RwRenderStateSet(rwRENDERSTATEVERTEXALPHAENABLE, (void *)TRUE);
    RwRenderStateSet(rwRENDERSTATESRCBLEND, (void *)rwBLENDSRCALPHA);
    RwRenderStateSet(rwRENDERSTATEDESTBLEND, (void *)rwBLENDINVSRCALPHA);
    RwRenderStateSet(rwRENDERSTATEFOGENABLE, (void *)TRUE);
    RwRenderStateSet(rwRENDERSTATECULLMODE, (void *)rwCULLMODECULLNONE);

    SetAmbientColours();
    DeActivateDirectional();

    RenderOrderedList(m_alphaReallyDrawLastList, VT_TRANSP_DRAW_LAST_N);

    RwRenderStateSet(rwRENDERSTATEFOGENABLE, (void *)FALSE);
}

float CVisibilityPlugins::GetDistanceSquaredFromCamera(RwFrame *pFrame)
{
    RwMatrix *pMatrix = RwFrameGetLTM(pFrame);
    RwV3d *pAtomPosn = RwMatrixGetPos(pMatrix);
    // Accepted as readable (maintainer, 2026-11-24; was FAKEMATCH #3489).
    // dx, dy and dz aren't in libGTASA's DWARF, which has `RwV3d result` (Android's RwV3dSub into
    // it and RwV3dDotProduct(&result, &result)); that form is 6 bytes off with cl, here and where this is inlined
    float dx = pAtomPosn->x - ms_pCameraPosn->x;
    float dy = pAtomPosn->y - ms_pCameraPosn->y;
    float dz = pAtomPosn->z - ms_pCameraPosn->z;

    return dx * dx + dy * dy + dz * dz;
}

float CVisibilityPlugins::GetDistanceSquaredFromCamera(RwV3d *pVec)
{
    // Accepted as readable (maintainer, 2026-11-24; was FAKEMATCH #3489).
    // as above, libGTASA's DWARF has `RwV3d result`, not dx/dy/dz (Android's form is 6 bytes off)
    float dx = pVec->x - ms_pCameraPosn->x;
    float dy = pVec->y - ms_pCameraPosn->y;
    float dz = pVec->z - ms_pCameraPosn->z;

    return dx * dx + dy * dy + dz * dz;
}
