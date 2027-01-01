// PC's CCustomCarEnvMapPipeline (src/Game/Pipes/MBR/CustomCarEnvMapPipeline.cpp) on the GL ES 2 renderer (#4451): the
// same code (the env map, atomic and specular plugins, the materials' passes, the second env map's movement) but for
// what was D3D9's, which is RWMBR's through renderer/glue/custompipes.h. Each such place is marked `PC D3D9:` with what
// PC's did. PC's D3D9 instance callback has no use here: RWMBR's node instances the vertices itself.
#include "Pipes/MBR/CustomCarEnvMapPipeline.h"
#include "Pipes/MBR/CustomPipelinesCommon.h"
#include "Maths/Vector.h"
#include "RwStuff/PipelinePlugin.h"
#include "plugin/matfx/effectPipes.h"
#include <math.h>
#include <string.h>
#include <stddef.h>
#include "Effects/fx.h"
#include "ModelInfo/VehicleModelInfo.h"
#include "Renderer/clouds.h"
#include "RwStuff/lights.h"
#include "RwStuff/VisibilityPlugins.h"
#if defined(PLATFORM_VITA)
#include "Renderer/HierarchyIds.h"
#include "RwStuff/NodeNamePlugin.h"
#include <utility>
#include <vector>
#endif

#include "../glue/custompipes.h"


// name ours, not the original's (unconfirmed): a material's slot in the specular map plugin (the env map plugin's
// ENVMAPPIPEDATAPTRPTR is CustomCarEnvMapPipeline.h's)
#define SPECMAPPIPEDATAPTRPTR(_material) \
    ((CustomSpecMapPipeMaterialData **)((uint8 *)(_material) + CCustomCarEnvMapPipeline::ms_specularMapPluginOffset))
// the specular map plugin's data itself, as ENVMAPPIPEDATAPTR is the env map plugin's
#define SPECMAPPIPEDATAPTR(_material) (*SPECMAPPIPEDATAPTRPTR(_material))

int32 CCustomCarEnvMapPipeline::ms_envMapPluginOffset = -1;
int32 CCustomCarEnvMapPipeline::ms_envMapAtmPluginOffset = -1;
int32 CCustomCarEnvMapPipeline::ms_specularMapPluginOffset = -1;
// GTASA_RENDER_SET: one renderer of several in one exe (the clang-built Windows one, tools/modernrender.py, #4688),
// where PC's D3D9 set defines it too and the game sets it: that one copy, the D3D9 set's, for both
#if !defined(GTASA_RENDER_SET)
float CCustomCarEnvMapPipeline::m_EnvMapLightingMult = 1.0f;
#endif
CustomSpecMapPipeMaterialDataPool *CCustomCarEnvMapPipeline::m_gSpecMapPipeMatDataPool;
CustomEnvMapPipeAtomicDataPool *CCustomCarEnvMapPipeline::m_gEnvMapPipeAtmDataPool;
CustomEnvMapPipeMaterialDataPool *CCustomCarEnvMapPipeline::m_gEnvMapPipeMatDataPool;
RxPipeline *CCustomCarEnvMapPipeline::ObjPipeline;
CustomEnvMapPipeMaterialData CCustomCarEnvMapPipeline::fakeEnvMapPipeMatData;
// The light the specular pass sets (PC's file's, unk_c02cb0), which CClouds::RenderHorizon fills. PC D3D9: a
// D3DLIGHT9; its members here are the ones PC sets (a directional light, so no position, range or attenuation)
static struct
{
    RwV3d Direction;
    RwRGBAReal Diffuse;
    RwRGBAReal Ambient;
    RwRGBAReal Specular;
} specularLight;

CCustomCarEnvMapPipeline::CCustomCarEnvMapPipeline()
{
}

CCustomCarEnvMapPipeline::~CCustomCarEnvMapPipeline()
{
}

RpMaterial *CCustomCarEnvMapPipeline::CustomPipeMaterialSetup(RpMaterial *pMaterial, void *__unused__)
{
    CARFX_SET_PASS_CFG(pMaterial, 0);

    const RpMatFXMaterialFlags effects = RpMatFXMaterialGetEffects(pMaterial);
    if (effects == rpMATFXEFFECTENVMAP)
        SetFxEnvTexture(pMaterial, NULL);

    uint32 passMask = 0;

    if (GetFxEnvShininess(pMaterial) != 0.0f)
    {
        RwTexture *pEnvMapTex = GetFxEnvTexture(pMaterial);
        if (pEnvMapTex)
        {
            if (IsTextureUsingEnvMap2FX(GetFxEnvTexture(pMaterial)))
                passMask = CARFX_ENVMAP2_PASS_BIT;
            else
                passMask = CARFX_ENVMAP1_PASS_BIT;
        }
    }

    if (GetFxSpecSpecularity(pMaterial) != 0.0f && GetFxSpecTexture(pMaterial))
        passMask |= CARFX_SPECMAP_PASS_BIT;

    uint32 matPassMask = CARFX_GET_PASS_CFG(pMaterial);
    matPassMask &= ~CARFX_PASS_BITS;
    matPassMask |= passMask;
    CARFX_SET_PASS_CFG(pMaterial, matPassMask);

    return pMaterial;
}

RpAtomic *CCustomCarEnvMapPipeline::CustomPipeAtomicSetup(RpAtomic *pAtomic)
{
    RpGeometry *pGeometry = RpAtomicGetGeometry(pAtomic);

    RpGeometryForAllMaterials(pGeometry, CustomPipeMaterialSetup, NULL);
    pAtomic->pipeline = ObjPipeline;
    SetPipelineID(pAtomic, CUSTOM_CAR_ENVMAP_PIPE_ID);

    return pAtomic;
}

// Android's _rpMatFXSyncEnvMap1Data
static RwBool D3D9GetTransScaleVector(CustomEnvMapPipeMaterialData *pEnvMatData, RpAtomic *pAtomic, RwV2d *outVec)
{
    float fTransSclX = pEnvMatData->GetfEnvTransSclX();
    float fTransSclY = pEnvMatData->GetfEnvTransSclY();
    const float WIDTH_OF_SECTOR = fTransSclX * 50.0f;
    const float DEPTH_OF_SECTOR = fTransSclY * 50.0f;

    RpClump *currentClump = RpAtomicGetClump(pAtomic);
    const RwMatrix *atomicLtm;

    if (currentClump)
        atomicLtm = RwFrameGetLTM(RpClumpGetFrame(currentClump));
    else
        atomicLtm = RwFrameGetLTM(RpAtomicGetFrame(pAtomic));

    RwV3d MapPos = atomicLtm->pos;

    float fInvWidth = 1.0f / WIDTH_OF_SECTOR;
    outVec->x = -((MapPos.x - WIDTH_OF_SECTOR * (int)(MapPos.x * fInvWidth)) * fInvWidth);
    float fInvDepth = 1.0f / DEPTH_OF_SECTOR;
    outVec->y = -((MapPos.y - DEPTH_OF_SECTOR * (int)(MapPos.y * fInvDepth)) * fInvDepth);

    return TRUE;
}

// real name unknown: named from its use in CCustomCarEnvMapPipeline::CustomPipeRenderCB (was sub_5d8590)
static bool CalculateEnvMapTransScale(RpAtomic *pAtomic, CustomEnvMapPipeMaterialData *pEnvMatData,
                       CustomEnvMapPipeAtomicData *pAtomicData, RwV2d *outVec)
{
    RpClump *currentClump = RpAtomicGetClump(pAtomic);
    const RwMatrix *atomicLtm;

    if (currentClump)
        atomicLtm = RwFrameGetLTM(RpClumpGetFrame(currentClump));
    else
        atomicLtm = RwFrameGetLTM(RpAtomicGetFrame(pAtomic));

    float fTransSclX = pEnvMatData->GetfEnvTransSclX();
    float fTransSclY = pEnvMatData->GetfEnvTransSclY();
    const float WIDTH_OF_SECTOR = fTransSclX * 50.0f;
    const float DEPTH_OF_SECTOR = fTransSclY * 50.0f;
    RwV3d MapPos = atomicLtm->pos;
    float fOffsetU = pAtomicData->fOffsetU;
    uint16 nFrame = (uint16)RWSRCGLOBAL(renderFrame);

    if (pEnvMatData->nCurrentRenderFrame != nFrame)
    {
        pEnvMatData->nCurrentRenderFrame = nFrame;

        int32 nSectorY = (1.0f / DEPTH_OF_SECTOR) * MapPos.y;
        int32 nSectorX = (1.0f / WIDTH_OF_SECTOR) * MapPos.x;

        // Each sector's fraction counts up across an odd sector and down across an even one
        float fU = (nSectorX & 1) ? CMaths::Abs((nSectorX * WIDTH_OF_SECTOR - MapPos.x) * (1.0f / WIDTH_OF_SECTOR))
                                  : 1.0f - CMaths::Abs((nSectorX * WIDTH_OF_SECTOR - MapPos.x) * (1.0f / WIDTH_OF_SECTOR));
        float fV = (nSectorY & 1) ? CMaths::Abs((nSectorY * DEPTH_OF_SECTOR - MapPos.y) * (1.0f / DEPTH_OF_SECTOR))
                                  : 1.0f - CMaths::Abs((nSectorY * DEPTH_OF_SECTOR - MapPos.y) * (1.0f / DEPTH_OF_SECTOR));
        float fDist = fV + fU;

        float fPrevX = pAtomicData->fPrevMapPosX;
        float fPrevY = pAtomicData->fPrevMapPosY;

        int32 nPrevSectorY = (1.0f / DEPTH_OF_SECTOR) * fPrevY;
        int32 nPrevSectorX = (1.0f / WIDTH_OF_SECTOR) * fPrevX;

        fU = (nPrevSectorX & 1) ? CMaths::Abs((nPrevSectorX * WIDTH_OF_SECTOR - fPrevX) * (1.0f / WIDTH_OF_SECTOR))
                                : 1.0f - CMaths::Abs((nPrevSectorX * WIDTH_OF_SECTOR - fPrevX) * (1.0f / WIDTH_OF_SECTOR));
        fV = (nPrevSectorY & 1) ? CMaths::Abs((nPrevSectorY * DEPTH_OF_SECTOR - fPrevY) * (1.0f / DEPTH_OF_SECTOR))
                                : 1.0f - CMaths::Abs((nPrevSectorY * DEPTH_OF_SECTOR - fPrevY) * (1.0f / DEPTH_OF_SECTOR));
        float fPrevDist = fV + fU;

        // One of equal forms (was FAKEMATCH #2659), accepted as the original's: class T, maintainer 2026-11-20

        // on #3296.
        // vecMove by its constructor and the test through an inline, so its fields are numbered after vecForward's
        // (the dot product's x term); the written-out sum is 2 bytes off. MagnitudeSqr, not Magnitude2DSqr (the same
        // bytes): the original's copy of CVector::Magnitude2DSqr (61c0f0) is among TaskAttack.cpp's, so this earlier
        // object didn't use it (#3751)
        CVector vecMove(MapPos.x - fPrevX, MapPos.y - fPrevY, 0.0f);

        bool bBackwards = false;
        if (vecMove.MagnitudeSqr() > 0.0f)
        {
            CVector vecForward(atomicLtm->up);

            vecMove.Normalise();
            vecForward.Normalise();

            if (DotProduct(vecForward, vecMove) < 0.0f)
                bBackwards = true;
        }

        if (bBackwards)
        {
            fOffsetU -= CMaths::Abs(fPrevDist - fDist);
            if (fOffsetU < 0.0f)
                fOffsetU += 1.0f;
        }
        else
        {
            fOffsetU += CMaths::Abs(fPrevDist - fDist);
            if (fOffsetU >= 1.0f)
                fOffsetU -= 1.0f;
        }

        pAtomicData->fOffsetU = fOffsetU;
        pAtomicData->fPrevMapPosX = MapPos.x;
        pAtomicData->fPrevMapPosY = MapPos.y;
    }

    RwV3d vecAt = atomicLtm->at;
    float fV = vecAt.x + vecAt.y;

    fV = MIN(fV, 0.1f);
    fV = MAX(fV, 0.0f);

    if (vecAt.z < 0.0f)
        fV = 1.0f - fV;

    outVec->x = -fOffsetU;
    outVec->y = fV;

    return true;
}

#if defined(PLATFORM_VITA)
bool VitaPanelFusionAtomic(RpAtomic *atomic, uint64_t *skipMask);
#endif
// One material's env/spec/colour state around a single draw (a mesh of
// CustomPipeRenderCB, or a merged panel group of build 90): the state
// setup is PC's CustomPipeRenderCB per-mesh body, unchanged.
static void DrawCarMaterial(RpMaterial *pMaterial, RpAtomic *atomic, RwUInt32 flags,
                            void (*draw)(void *), void *drawCtx)
{
#if defined(PLATFORM_VITA)
    const bool vitaSampled = VitaInstrSampled() != 0;
    unsigned long long vitaT0 = vitaSampled ? VitaPerfNowUs() : 0;
    unsigned long long vitaTMark = vitaT0;
#endif
    float fLightingMult = CCustomCarEnvMapPipeline::GetEnvMapLightingMult() * 1.85f;
    const RwUInt32 geometryFlags = RpGeometryGetFlags(RpAtomicGetGeometry(atomic));
    const bool bNoExtraPasses = (CVisibilityPlugins::GetAtomicId(atomic) &
                                 (VEHICLE_ATOMIC_PIPE_NO_EXTRA_PASSES_LOD | VEHICLE_ATOMIC_PIPE_NO_EXTRA_PASSES)) != 0;
    const bool bScorched = (CVisibilityPlugins::GetAtomicId(atomic) & VEHICLE_ATOMIC_PIPE_NO_EXTRA_PASSES) &&
                           !(RpLightGetFlags(pDirect) & rpLIGHTLIGHTATOMICS);
    const RwBool lighting = PortPipeLightingEnabled();

    uint32 passMask = CARFX_GET_PASS_CFG(pMaterial);
    CustomEnvMapPipeMaterialData *pEnvMatData = ENVMAPPIPEDATAPTR(pMaterial);
    bool bEnvMap1 = (passMask & CARFX_ENVMAP1_PASS_BIT) && !bNoExtraPasses;
    bool bEnvMap2 = (passMask & CARFX_ENVMAP2_PASS_BIT) && !bNoExtraPasses &&
                    ((geometryFlags & rpGEOMETRYTEXTURED2) ? true : false);
    bool bSpecMap;
    float fSpecular;
    float fPower;

    if (g_fx.GetFxQuality() >= FX_QUALITY_HIGH)
        bSpecMap = (passMask >> 2) & 1;
    else
        bSpecMap = (passMask & CARFX_SPECMAP_PASS_BIT) && !bNoExtraPasses;
    if (bScorched)
        bSpecMap = false;

    if (bSpecMap && lighting)
    {
#if defined(PLATFORM_VITA)
        if (vitaSampled) VitaTraceAdd(VT_VEH_PIPE_SPEC, 1);
#endif
        CustomSpecMapPipeMaterialData *pSpecMatData = SPECMAPPIPEDATAPTR(pMaterial);

        fSpecular = fLightingMult * pSpecMatData->fSpecularity * 2.0f;
        if (fSpecular > 1.0f)
            fSpecular = 1.0f;

        fPower = pSpecMatData->fSpecularity * 100.0f;

        PortPipeSetSpecular(&specularLight.Direction, &specularLight.Specular, fSpecular, fPower,
                            specularLight.Ambient.red, specularLight.Diffuse.red);
    }
    else
    {
        fSpecular = 0.0f;
        fPower = 0.0f;
    }

#if defined(PLATFORM_VITA)
    if (vitaSampled) {
        unsigned long long now = VitaPerfNowUs();
        VitaPerfAddUs(VP_VEH_PIPE_SPEC, (unsigned int)(now - vitaTMark));
        vitaTMark = now;
    }
#endif
    if (bEnvMap1)
    {
#if defined(PLATFORM_VITA)
        if (vitaSampled) VitaTraceAdd(VT_VEH_PIPE_ENV1, 1);
#endif
        RwV2d transScale;

        transScale.x = 0.0f;
        transScale.y = 0.0f;

        D3D9GetTransScaleVector(pEnvMatData, atomic, &transScale);

        const RwReal u[4] = {pEnvMatData->GetfEnvScaleX(), 0.0f, transScale.x, 0.0f};
        const RwReal v[4] = {0.0f, pEnvMatData->GetfEnvScaleY(), transScale.y, 0.0f};
        const RwReal w[4] = {0.0f, 0.0f, 1.0f, 0.0f};

        int32 shininess = pEnvMatData->GetfShininess() * fLightingMult * ENVMAP_SHININESS_SCALE;
        if (shininess > 255)
            shininess = 255;

        PortPipeSetEnvMap(pEnvMatData->pEnvTexture, FALSE, u, v, w, (RwUInt8)shininess / 255.0f, 0.0f, 0.0f);
    }

#if defined(PLATFORM_VITA)
    if (vitaSampled) {
        unsigned long long now = VitaPerfNowUs();
        VitaPerfAddUs(VP_VEH_PIPE_ENV1, (unsigned int)(now - vitaTMark));
        vitaTMark = now;
    }
#endif
    if (bEnvMap2)
    {
#if defined(PLATFORM_VITA)
        if (vitaSampled) VitaTraceAdd(VT_VEH_PIPE_ENV2, 1);
#endif
        RwV2d transScale;

        transScale.x = 0.0f;
        transScale.y = 0.0f;

        CustomEnvMapPipeAtomicData *pAtomicData = CCustomCarEnvMapPipeline::AllocEnvMapPipeAtomicData(atomic);
        if (pAtomicData)
            CalculateEnvMapTransScale(atomic, pEnvMatData, pAtomicData, &transScale);

        const RwReal u[4] = {1.0f, 0.0f, transScale.x, 0.0f};
        const RwReal v[4] = {0.0f, 1.0f, transScale.y, 0.0f};
        const RwReal w[4] = {0.0f, 0.0f, 0.0f, 1.0f};

        int32 shininess = fLightingMult * 24.0f;
        if (shininess > 255)
            shininess = 255;

        PortPipeSetEnvMap(pEnvMatData->pEnvTexture, TRUE, u, v, w, 0.0f, 0.0f, (RwUInt8)shininess / 255.0f);
    }

    RwRGBA savedColor = pMaterial->color;
    if (lighting)
    {
        RwRGBA color;
        color.red = pMaterial->color.red;
        color.green = pMaterial->color.green;
        color.blue = pMaterial->color.blue;
        color.alpha = pMaterial->color.alpha;

        switch (*(RwUInt32 *)&color & 0xFFFFFF)
        {
        case 0x3CFF:
        case 0xAFFF:
        case 0xFF3C:
        case 0xFFB9:
        case 0xAF00FF:
        case 0xC8FF00:
        case 0xFF00FF:
        case 0xFFFF00:
            color.red = color.green = color.blue = 0;
            break;
        }

        pMaterial->color = color;
    }

#if defined(PLATFORM_VITA)
    if (vitaSampled) {
        unsigned long long now = VitaPerfNowUs();
        VitaPerfAddUs(VP_VEH_PIPE_ENV2, (unsigned int)(now - vitaTMark));
        VitaPerfAddUs(VP_VEH_PIPE_SETUP, (unsigned int)(now - vitaT0));
        vitaTMark = now;
    }
#endif
    draw(drawCtx);
#if defined(PLATFORM_VITA)
    if (vitaSampled)
        VitaPerfAddUs(VP_VEH_PIPE_BASE,
                      (unsigned int)(VitaPerfNowUs() - vitaTMark));
#endif

    pMaterial->color = savedColor;

    if (bEnvMap1 || bEnvMap2)
        PortPipeResetEnvMap();

    if (bSpecMap && lighting)
        PortPipeResetSpecular();
}

struct DrawMeshCtx
{
    RwResEntry *repEntry;
    RwInt32 mesh;
    RwUInt32 flags;
};
static void DrawMeshCB(void *ctx)
{
    DrawMeshCtx *c = (DrawMeshCtx *)ctx;
    PortPipeDrawMesh(c->repEntry, c->mesh, c->flags);
}

#if defined(PLATFORM_VITA)
/* build 90 panelfusion: the fusion build 89 panelgroupsim measured
   (panelSaved ~80 draws/frame in Las Venturas night, 33-47 in city
   driving). A vehicle's opaque static panel meshes are merged once
   per clump into one stored GPU array per material+format group,
   vertices transformed into clump-root space, and drawn in one draw
   per group at the first eligible atomic that reaches
   CustomPipeRenderCB; the eligible meshes themselves are skipped.
   Everything else (alpha/glass in the sorted list, doors, bonnet,
   boot, wheels, damaged variants, upgrades, _vlo) keeps the exact
   current path and order: no pop-in, transparent order untouched.
   Conservative eligibility, stricter than the 89 simulation:
   - cars only, clump alpha 255, hi-detail distance (the _vlo atomic
     never coexists with the merged hi-detail panels);
   - atomic on RenderVehicleHiDetailCB or, build 92,
     RenderVehicleHiDetailAlphaCB (the chassis atomic carries glass
     in the same geometry, so any alpha material puts the whole
     body on the alpha callback and builds 90/91 rejected it whole:
     panelRejCb 286 meshes/frame in Las Venturas night in the 91
     log, panelSaved still zero; only its opaque meshes merge, the
     merged groups draw in the opaque phase from that callback
     before the atomic joins the sorted alpha list, and the glass
     meshes keep the exact current sorted order), no
     alpha/upgrade/door/top/flat/side bits (side bits are what the
     component culling keys on, so nothing merged can be culled),
     not the damaged variant;
   - nearest hierarchy-id frame at/above the atomic is chassis/
     bumper/wing/exhaust with no movable ancestor (wheel/door/
     bonnet/boot/windscreen), name without _vlo/_dam (build 91: the
     chassis atomic sits on a child frame with no hierarchy id of
     its own -- only damageable components are collapsed onto their
     dummy frame in PreprocessHierarchy -- so build 90's whitelist
     on the atomic's own frame rejected the whole body, and the
     bumpers/exhaust it did admit carry FRONT/REAR bits, which the
     bits check then rejected: fusion armed never. Build 91 walks
     up to the nearest id frame instead, and counts every rejection
     reason so the next log names whatever still blocks);
   - trilist or tristrip indexed geometry (build 94: the 93
     measurement proved the chassis geometry is triangle strip --
     meshFlags 0x1, 87.2 meshes/frame rejected on format alone in
     Las Venturas night, frame rejections being correct movable
     exclusions -- so strips are expanded to a triangle list when
     the merged group is built, alternating winding and dropping
     degenerate triangles, which is also how strip restarts are
     encoded; no piece criterion is relaxed), one morph target,
     not native;
   - material alpha 255, no envmap2 pass (its offset is per-atomic),
     prelit alpha all 255 where prelit.
   Group key is the full draw state: texture, colour, pipeline,
   surface properties, geometry flags + texcoord sets, pass mask,
   env/spec data and the atomic extra-passes bits. The cache is
   validated every Begin by a signature over the eligible sequence
   (atomics, geometries, materials, keys, relative matrices); any
   divergence rebuilds the merged buffers, so a colour/remap/plate
   change or a reused clump pointer cannot draw stale panels. If no
   eligible atomic reaches the render callback, End draws the groups
   at ResetAfterRender (materials still mutated, cull still none)
   and counts a fallback, so panels can never go missing. */
namespace {

struct PanelKey
{
    RwTexture *texture;
    uint32 colour;
    RxPipeline *pipeline;
    uint32 ambient;
    uint32 specular;
    uint32 diffuse;
    uint32 geomFlags;
    int32 numTexCoordSets;
    uint32 passMask;
    RwTexture *envTexture;
    uint32 envScaleX;
    uint32 envScaleY;
    uint32 envTransX;
    uint32 envTransY;
    uint32 envShininess;
    RwTexture *specTexture;
    uint32 specularity;
    int32 matfxEffects;
    uint32 extraPassBits;
    bool operator==(const PanelKey &o) const { return memcmp(this, &o, sizeof(PanelKey)) == 0; }
};

struct PanelMeshRef
{
    RpAtomic *atomic;
    int32 meshIndex;
    RpMaterial *material;
    PanelKey key;
    RwMatrix rel;
};

struct PanelGroup
{
    PanelKey key;
    RpAtomic *repAtomic;
    RpMaterial *repMaterial;
    void *arrayRef;
    RwUInt32 stride;
    RwUInt32 numVertices;
    RwUInt32 numIndices;
    int32 meshCount;
};

struct PanelCache
{
    RpClump *clump;
    int32 modelIndex;
    uint64_t signature;
    std::vector<PanelGroup> groups;
    int32 eligible;
    int32 totalMeshes;
};

std::vector<PanelCache> s_panelCaches;

struct PanelCtx
{
    RpClump *clump;
    int32 cacheIndex;
    bool drawn;
    bool culled;
    std::vector<std::pair<RpAtomic *, uint64_t> > skip;
    PanelCtx() : clump(NULL), cacheIndex(-1), drawn(false), culled(false) {}
};
PanelCtx s_panelCtx;

uint64_t PanelHash(uint64_t h, const void *data, size_t size)
{
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < size; i++)
    {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}
template <typename T> uint64_t PanelHashVal(uint64_t h, const T &v) { return PanelHash(h, &v, sizeof(T)); }

/* Build 93 (measurement only): same eligibility as 91/92, but the
   rejection carries its sub-reason: 1 movable ancestor, 2 _vlo/_dam
   in the path, 3 nearest hierarchy id outside the whitelist,
   4 no id and no chassis name. 0 = eligible. */
int32 PanelFrameRejectReason(RwFrame *frame, RwFrame *root, int32 *nearestIdOut)
{
    if (nearestIdOut)
        *nearestIdOut = 0;
    if (!frame)
        return 4;
    /* Build 91: the atomic's own frame usually has no hierarchy id
       (chassis_ok under the chassis frame; only damageable parts are
       collapsed onto their dummy). Eligibility is decided by the
       nearest id-bearing frame at/above the atomic, root excluded
       (its id slot holds the model-info pointer). A chassis-named
       frame also qualifies on its own, in case a model hangs the
       body atomic straight off the root. */
    int32 nearestId = 0;
    bool chassisNamed = false;
    for (RwFrame *f = frame; f && f != root; f = RwFrameGetParent(f))
    {
        int32 id = (int32)CVisibilityPlugins::GetFrameHierarchyId(f);
        if ((id >= CAR_WHEEL_RF && id <= CAR_DOOR_LR) || id == CAR_BONNET || id == CAR_BOOT ||
            id == CAR_WINDSCREEN)
        {
            if (nearestIdOut)
                *nearestIdOut = id;
            return 1;
        }
        const char *name = GetFrameNodeName(f);
        if (name && (strstr(name, "_vlo") || strstr(name, "_dam")))
        {
            if (nearestIdOut)
                *nearestIdOut = nearestId;
            return 2;
        }
        if (f == frame && name && strncmp(name, "chassis", 7) == 0)
            chassisNamed = true;
        if (nearestId == 0 && id != 0)
            nearestId = id;
    }
    if (nearestIdOut)
        *nearestIdOut = nearestId;
    if (nearestId == CAR_CHASSIS || nearestId == CAR_BUMPFRONT || nearestId == CAR_BUMPREAR ||
        nearestId == CAR_WING_RF || nearestId == CAR_WING_LF || nearestId == CAR_EXHAUST)
        return 0;
    if (chassisNamed && nearestId == 0)
        return 0;
    return nearestId != 0 ? 3 : 4;
}

bool PanelFrameEligible(RwFrame *frame, RwFrame *root)
{
    return PanelFrameRejectReason(frame, root, NULL) == 0;
}

RwMatrix PanelRelativeMatrix(RwFrame *frame, RwFrame *root)
{
    RwMatrix rel;
    memset(&rel, 0, sizeof(rel));
    rel.right.x = 1.0f;
    rel.up.y = 1.0f;
    rel.at.z = 1.0f;
    for (RwFrame *f = frame; f && f != root; f = RwFrameGetParent(f))
    {
        RwMatrix next;
        RwMatrixMultiply(&next, &rel, RwFrameGetMatrix(f));
        rel = next;
    }
    return rel;
}

struct PanelScan
{
    RwFrame *root;
    std::vector<PanelMeshRef> refs;
    int32 totalMeshes;
    bool invalid;
    /* build 91: rejection aggregates (mesh counts), flushed to the
       VT_PANEL_REJ_* counters once per Begin */
    int32 rejCallback, rejDamaged, rejFrame, rejBitsSide, rejBitsOther, rejGeom;
    int32 rejMeshAlpha, rejMeshEnvmap2, rejMeshPrelit, rejMeshBad;
    /* build 93 sub-reasons (mesh counts, sums = rejFrame/rejGeom) */
    int32 rejFrameMovable, rejFrameVloDam, rejFrameIdOut, rejFrameNoChassis;
    int32 rejGeomNative, rejGeomMorph, rejGeomMeshIdx, rejGeomSize, rejGeomOther;
    /* build 93 sample: first frame/geom rejection of this vehicle */
    bool sampleFrame, sampleGeom;
    char sampleFrameName[32];
    int32 sampleFrameId, sampleNearestId, sampleFrameReason;
    uint32 sampleGeomFlags, sampleMeshFlags;
    int32 sampleGeomMeshes, sampleGeomVerts, sampleGeomMorph, sampleGeomReason;
    PanelScan()
        : root(NULL), totalMeshes(0), invalid(false), rejCallback(0), rejDamaged(0), rejFrame(0),
          rejBitsSide(0), rejBitsOther(0), rejGeom(0), rejMeshAlpha(0), rejMeshEnvmap2(0),
          rejMeshPrelit(0), rejMeshBad(0), rejFrameMovable(0), rejFrameVloDam(0),
          rejFrameIdOut(0), rejFrameNoChassis(0), rejGeomNative(0), rejGeomMorph(0),
          rejGeomMeshIdx(0), rejGeomSize(0), rejGeomOther(0), sampleFrame(false),
          sampleGeom(false), sampleFrameId(0), sampleNearestId(0), sampleFrameReason(0),
          sampleGeomFlags(0), sampleMeshFlags(0), sampleGeomMeshes(0), sampleGeomVerts(0),
          sampleGeomMorph(0), sampleGeomReason(0)
    {
        sampleFrameName[0] = '\0';
    }
};

RpAtomic *PanelScanAtomicCB(RpAtomic *atomic, void *data)
{
    PanelScan *scan = (PanelScan *)data;
    RpGeometry *geom = RpAtomicGetGeometry(atomic);
    if (!geom || !geom->mesh)
        return atomic;
    bool renderable = (RpAtomicGetFlags(atomic) & rpATOMICRENDER) != 0;
    if (renderable)
        scan->totalMeshes += geom->mesh->numMeshes;

    if (!renderable)
        return atomic;
    /* Build 91: same criteria as 90, checked one by one in an order
       that attributes each rejected atomic's meshes to the first
       blocker (callback, damaged, frame, side/front/rear bits, other
       bits, geometry), so the log can name what still prevents
       fusion instead of panelSaved staying a silent zero. */
    int32 atomicId = CVisibilityPlugins::GetAtomicId(atomic);
    int32 meshes = geom->mesh->numMeshes;
    if (RpAtomicGetRenderCallBack(atomic) != CVisibilityPlugins::RenderVehicleHiDetailCB &&
        RpAtomicGetRenderCallBack(atomic) != CVisibilityPlugins::RenderVehicleHiDetailAlphaCB)
    {
        scan->rejCallback += meshes;
        return atomic;
    }
    if ((atomicId & VEHICLE_ATOMIC_MASK) == VEHICLE_ATOMIC_DAMAGED)
    {
        scan->rejDamaged += meshes;
        return atomic;
    }
    {
        int32 nearestId = 0;
        int32 frameReason = PanelFrameRejectReason(RpAtomicGetFrame(atomic), scan->root, &nearestId);
        if (frameReason != 0)
        {
            scan->rejFrame += meshes;
            if (frameReason == 1)
                scan->rejFrameMovable += meshes;
            else if (frameReason == 2)
                scan->rejFrameVloDam += meshes;
            else if (frameReason == 3)
                scan->rejFrameIdOut += meshes;
            else
                scan->rejFrameNoChassis += meshes;
            if (!scan->sampleFrame)
            {
                scan->sampleFrame = true;
                const char *fname = GetFrameNodeName(RpAtomicGetFrame(atomic));
                snprintf(scan->sampleFrameName, sizeof(scan->sampleFrameName), "%s",
                         fname ? fname : "(null)");
                scan->sampleFrameId =
                    (int32)CVisibilityPlugins::GetFrameHierarchyId(RpAtomicGetFrame(atomic));
                scan->sampleNearestId = nearestId;
                scan->sampleFrameReason = frameReason;
            }
            return atomic;
        }
    }
    if (atomicId & (VEHICLE_ATOMIC_LEFT | VEHICLE_ATOMIC_RIGHT | VEHICLE_ATOMIC_FRONT | VEHICLE_ATOMIC_REAR))
    {
        scan->rejBitsSide += meshes;
        return atomic;
    }
    if (atomicId & (VEHICLE_ATOMIC_ALPHA | VEHICLE_ATOMIC_UPGRADE | VEHICLE_ATOMIC_FRONTDOOR |
                    VEHICLE_ATOMIC_REARDOOR | VEHICLE_ATOMIC_TOP | VEHICLE_ATOMIC_FLAT |
                    VEHICLE_ATOMIC_DONTRENDERALPHA))
    {
        scan->rejBitsOther += meshes;
        return atomic;
    }
    {
        /* build 93: same geometry criteria, attributed to the first
           sub-reason (native / morph / unindexed-or-non-trilist /
           size limits / other missing arrays) */
        int32 geomReason = 0;
        if (geom->flags & (rpGEOMETRYNATIVE | rpGEOMETRYNATIVEINSTANCE))
            geomReason = 1;
        else if (geom->numMorphTargets != 1 || !geom->morphTarget || !geom->morphTarget->verts)
            geomReason = 2;
        else if ((geom->mesh->flags & rpMESHHEADERUNINDEXED) ||
                 ((geom->mesh->flags & rpMESHHEADERPRIMMASK) != 0 &&
                  (geom->mesh->flags & rpMESHHEADERPRIMMASK) != rpMESHHEADERTRISTRIP))
            geomReason = 3;
        else if (geom->mesh->numMeshes > 64 || geom->numVertices > 60000)
            geomReason = 4;
        else if (((geom->flags & rpGEOMETRYNORMALS) && !geom->morphTarget->normals) ||
                 ((geom->flags & rpGEOMETRYPRELIT) && !geom->preLitLum) ||
                 (geom->numTexCoordSets != 0 && !geom->texCoords[0]))
            geomReason = 5;
        if (geomReason != 0)
        {
            scan->rejGeom += meshes;
            if (geomReason == 1)
                scan->rejGeomNative += meshes;
            else if (geomReason == 2)
                scan->rejGeomMorph += meshes;
            else if (geomReason == 3)
                scan->rejGeomMeshIdx += meshes;
            else if (geomReason == 4)
                scan->rejGeomSize += meshes;
            else
                scan->rejGeomOther += meshes;
            if (!scan->sampleGeom)
            {
                scan->sampleGeom = true;
                scan->sampleGeomFlags = geom->flags;
                scan->sampleMeshFlags = geom->mesh->flags;
                scan->sampleGeomMeshes = geom->mesh->numMeshes;
                scan->sampleGeomVerts = geom->numVertices;
                scan->sampleGeomMorph = geom->numMorphTargets;
                scan->sampleGeomReason = geomReason;
            }
            return atomic;
        }
    }

    RwMatrix rel = PanelRelativeMatrix(RpAtomicGetFrame(atomic), scan->root);
    RpMesh *mesh = (RpMesh *)(geom->mesh + 1);
    for (int32 i = 0; i < geom->mesh->numMeshes; i++, mesh++)
    {
        RpMaterial *material = mesh->material;
        bool tristrip = (geom->mesh->flags & rpMESHHEADERPRIMMASK) == rpMESHHEADERTRISTRIP;
        if (!material || !mesh->indices || mesh->numIndices < 3 ||
            (!tristrip && (mesh->numIndices % 3) != 0))
        {
            scan->rejMeshBad++;
            continue;
        }
        if (material->color.alpha < 255)
        {
            scan->rejMeshAlpha++;
            continue;
        }
        uint32 passMask = CARFX_GET_PASS_CFG(material);
        if (passMask & CARFX_ENVMAP2_PASS_BIT)
        {
            scan->rejMeshEnvmap2++;
            continue;
        }
        bool bad = false;
        bool prelitAlpha = false;
        for (uint32 k = 0; k < mesh->numIndices; k++)
        {
            if (mesh->indices[k] >= (uint32)geom->numVertices)
            {
                bad = true;
                break;
            }
            if ((geom->flags & rpGEOMETRYPRELIT) && geom->preLitLum[mesh->indices[k]].alpha < 255)
            {
                prelitAlpha = true;
                break;
            }
        }
        if (bad)
        {
            scan->invalid = true;
            return atomic;
        }
        if (prelitAlpha)
        {
            scan->rejMeshPrelit++;
            continue;
        }
        PanelMeshRef ref;
        memset(&ref, 0, sizeof(ref));
        ref.atomic = atomic;
        ref.meshIndex = i;
        ref.material = material;
        ref.rel = rel;
        PanelKey &key = ref.key;
        key.texture = material->texture;
        key.colour = *(uint32 *)&material->color;
        key.pipeline = material->pipeline;
        key.ambient = *(uint32 *)&material->surfaceProps.ambient;
        key.specular = *(uint32 *)&material->surfaceProps.specular;
        key.diffuse = *(uint32 *)&material->surfaceProps.diffuse;
        key.geomFlags = geom->flags & rpGEOMETRYFLAGSMASK;
        key.numTexCoordSets = geom->numTexCoordSets;
        key.passMask = passMask;
        key.envTexture = CCustomCarEnvMapPipeline::GetFxEnvTexture(material);
        float envScaleX = CCustomCarEnvMapPipeline::GetFxEnvScaleX(material);
        float envScaleY = CCustomCarEnvMapPipeline::GetFxEnvScaleY(material);
        float envTransX = CCustomCarEnvMapPipeline::GetFxEnvTransSclX(material);
        float envTransY = CCustomCarEnvMapPipeline::GetFxEnvTransSclY(material);
        float envShininess = CCustomCarEnvMapPipeline::GetFxEnvShininess(material);
        key.envScaleX = *(uint32 *)&envScaleX;
        key.envScaleY = *(uint32 *)&envScaleY;
        key.envTransX = *(uint32 *)&envTransX;
        key.envTransY = *(uint32 *)&envTransY;
        key.envShininess = *(uint32 *)&envShininess;
        key.specTexture = CCustomCarEnvMapPipeline::GetFxSpecTexture(material);
        float specularity = CCustomCarEnvMapPipeline::GetFxSpecSpecularity(material);
        key.specularity = *(uint32 *)&specularity;
        key.matfxEffects = (int32)RpMatFXMaterialGetEffects(material);
        key.extraPassBits = (uint32)(atomicId & (VEHICLE_ATOMIC_PIPE_NO_EXTRA_PASSES_LOD |
                                                 VEHICLE_ATOMIC_PIPE_NO_EXTRA_PASSES));
        scan->refs.push_back(ref);
    }
    return atomic;
}

uint64_t PanelSignature(const PanelScan &scan)
{
    uint64_t h = 1469598103934665603ull;
    h = PanelHashVal(h, scan.refs.size());
    for (size_t i = 0; i < scan.refs.size(); i++)
    {
        const PanelMeshRef &ref = scan.refs[i];
        RpGeometry *geom = RpAtomicGetGeometry(ref.atomic);
        RpMesh *mesh = (RpMesh *)(geom->mesh + 1) + ref.meshIndex;
        h = PanelHashVal(h, ref.atomic);
        h = PanelHashVal(h, geom);
        h = PanelHashVal(h, ref.meshIndex);
        h = PanelHashVal(h, ref.material);
        h = PanelHash(h, &ref.key, sizeof(ref.key));
        h = PanelHash(h, &ref.rel, sizeof(ref.rel));
        h = PanelHashVal(h, geom->numVertices);
        h = PanelHashVal(h, mesh->numIndices);
        h = PanelHashVal(h, mesh->indices[0]);
        h = PanelHashVal(h, mesh->indices[mesh->numIndices - 1]);
        const RwV3d &v = geom->morphTarget->verts[mesh->indices[0]];
        h = PanelHash(h, &v, sizeof(v));
    }
    return h;
}

void PanelFreeGroups(PanelCache &cache)
{
    for (size_t i = 0; i < cache.groups.size(); i++)
        PortPipeDeleteMergedMesh(cache.groups[i].arrayRef);
    cache.groups.clear();
}

struct PanelGroupBuild
{
    PanelGroup group;
    std::vector<unsigned char> vertices;
    std::vector<RwUInt16> indices;
};

bool PanelBuildGroups(PanelCache &cache, const PanelScan &scan)
{
    std::vector<PanelGroupBuild> builds;
    for (size_t r = 0; r < scan.refs.size(); r++)
    {
        const PanelMeshRef &ref = scan.refs[r];
        RpGeometry *geom = RpAtomicGetGeometry(ref.atomic);
        RpMesh *mesh = (RpMesh *)(geom->mesh + 1) + ref.meshIndex;
        RwUInt32 stride = sizeof(RwV3d);
        if (ref.key.geomFlags & rpGEOMETRYNORMALS)
            stride += sizeof(RwV3d);
        if (ref.key.geomFlags & rpGEOMETRYPRELIT)
            stride += sizeof(RwRGBA);
        stride += ref.key.numTexCoordSets * sizeof(RwTexCoords);

        PanelGroupBuild *build = NULL;
        for (size_t g = 0; g < builds.size(); g++)
        {
            if (builds[g].group.key == ref.key && builds[g].group.numVertices + geom->numVertices <= 60000)
            {
                build = &builds[g];
                break;
            }
        }
        if (!build)
        {
            builds.push_back(PanelGroupBuild());
            build = &builds.back();
            memset(&build->group, 0, sizeof(build->group));
            build->group.key = ref.key;
            build->group.repAtomic = ref.atomic;
            build->group.repMaterial = ref.material;
            build->group.stride = stride;
        }
        std::vector<int32> remap(geom->numVertices, -1);
        for (uint32 k = 0; k < mesh->numIndices; k++)
        {
            uint32 src = mesh->indices[k];
            if (remap[src] < 0)
            {
                remap[src] = (int32)build->group.numVertices++;
                size_t offset = build->vertices.size();
                build->vertices.resize(offset + stride);
                unsigned char *dst = &build->vertices[offset];
                RwV3d pos;
                RwV3dTransformPoint(&pos, &geom->morphTarget->verts[src], &ref.rel);
                memcpy(dst, &pos, sizeof(pos));
                dst += sizeof(RwV3d);
                if (ref.key.geomFlags & rpGEOMETRYNORMALS)
                {
                    RwV3d normal;
                    RwV3dTransformVector(&normal, &geom->morphTarget->normals[src], &ref.rel);
                    float len = sqrtf(normal.x * normal.x + normal.y * normal.y + normal.z * normal.z);
                    if (len > 0.0f)
                    {
                        normal.x /= len;
                        normal.y /= len;
                        normal.z /= len;
                    }
                    memcpy(dst, &normal, sizeof(normal));
                    dst += sizeof(RwV3d);
                }
                if (ref.key.geomFlags & rpGEOMETRYPRELIT)
                {
                    memcpy(dst, &geom->preLitLum[src], sizeof(RwRGBA));
                    dst += sizeof(RwRGBA);
                }
                for (int32 t = 0; t < ref.key.numTexCoordSets; t++)
                {
                    memcpy(dst, &geom->texCoords[t][src], sizeof(RwTexCoords));
                    dst += sizeof(RwTexCoords);
                }
            }
        }
        /* Build 94: the merged array always draws GL_TRIANGLES, so a
           tristrip mesh is expanded here -- triangle i is
           (i, i+1, i+2) with the first two swapped on odd i to keep
           winding, and degenerate triangles (repeated index, which
           is also how strip restarts are encoded) are dropped. A
           trilist mesh emits its indices unchanged. */
        if ((geom->mesh->flags & rpMESHHEADERPRIMMASK) == rpMESHHEADERTRISTRIP)
        {
            for (uint32 k = 0; k + 2 < mesh->numIndices; k++)
            {
                uint32 a = mesh->indices[k];
                uint32 b = mesh->indices[k + 1];
                uint32 c = mesh->indices[k + 2];
                if (a == b || b == c || a == c)
                    continue;
                if (k & 1)
                {
                    uint32 tmp = a;
                    a = b;
                    b = tmp;
                }
                build->indices.push_back((RwUInt16)remap[a]);
                build->indices.push_back((RwUInt16)remap[b]);
                build->indices.push_back((RwUInt16)remap[c]);
            }
        }
        else
        {
            for (uint32 k = 0; k < mesh->numIndices; k++)
                build->indices.push_back((RwUInt16)remap[mesh->indices[k]]);
        }
        build->group.numIndices = (RwUInt32)build->indices.size();
        build->group.meshCount++;
    }
    for (size_t g = 0; g < builds.size(); g++)
    {
        PanelGroupBuild &build = builds[g];
        build.group.arrayRef = PortPipeCreateMergedMesh(
            &build.vertices[0], (RwUInt32)build.vertices.size(), build.group.numVertices,
            build.group.stride, &build.indices[0], build.group.numIndices,
            build.group.key.geomFlags, build.group.key.numTexCoordSets);
        if (!build.group.arrayRef)
        {
            for (size_t k = 0; k < builds.size(); k++)
                PortPipeDeleteMergedMesh(builds[k].group.arrayRef);
            return false;
        }
        cache.groups.push_back(build.group);
    }
    cache.eligible = (int32)scan.refs.size();
    cache.totalMeshes = scan.totalMeshes;
    return true;
}

struct DrawGroupCtx
{
    PanelGroup *group;
};
void DrawGroupCB(void *ctx)
{
    PanelGroup *group = ((DrawGroupCtx *)ctx)->group;
    PortPipeDrawMergedMesh(group->arrayRef, group->repMaterial, group->key.geomFlags, group->stride,
                           group->numVertices, group->numIndices, group->key.geomFlags);
}

void PanelDrawGroups(PanelCache &cache)
{
    PortPipePushMatrix(RwFrameGetLTM(RpClumpGetFrame(cache.clump)));
    for (size_t g = 0; g < cache.groups.size(); g++)
    {
        DrawGroupCtx ctx;
        ctx.group = &cache.groups[g];
        DrawCarMaterial(cache.groups[g].repMaterial, cache.groups[g].repAtomic,
                        cache.groups[g].key.geomFlags, DrawGroupCB, &ctx);
    }
    PortPipePopMatrix();
    VitaTraceAdd(VT_PANEL_VEHICLES, 1);
    VitaTraceAdd(VT_PANEL_MESHES, cache.totalMeshes);
    VitaTraceAdd(VT_PANEL_ELIGIBLE, cache.eligible);
    VitaTraceAdd(VT_PANEL_GROUPS, (int32)cache.groups.size());
}

}  // namespace

bool VitaPanelFusionAtomic(RpAtomic *atomic, uint64_t *skipMask)
{
    *skipMask = 0;
    if (!s_panelCtx.clump || RpAtomicGetClump(atomic) != s_panelCtx.clump)
        return false;
    for (size_t i = 0; i < s_panelCtx.skip.size(); i++)
    {
        if (s_panelCtx.skip[i].first == atomic)
        {
            *skipMask = s_panelCtx.skip[i].second;
            if (!s_panelCtx.drawn)
            {
                s_panelCtx.drawn = true;
                PanelDrawGroups(s_panelCaches[s_panelCtx.cacheIndex]);
            }
            return true;
        }
    }
    return false;
}

/* Build 92: called from RenderVehicleHiDetailAlphaCB after its
   culling check, before the atomic joins the sorted alpha list, so
   the merged opaque panels draw in the opaque phase and only the
   glass/transparent meshes ride the sorted list as today. */
extern "C" void VitaPanelFusionDrawOpaque(void *atomicPtr)
{
    RpAtomic *atomic = (RpAtomic *)atomicPtr;
    if (!s_panelCtx.clump || s_panelCtx.drawn || RpAtomicGetClump(atomic) != s_panelCtx.clump)
        return;
    for (size_t i = 0; i < s_panelCtx.skip.size(); i++)
    {
        if (s_panelCtx.skip[i].first == atomic)
        {
            s_panelCtx.drawn = true;
            PanelDrawGroups(s_panelCaches[s_panelCtx.cacheIndex]);
            return;
        }
    }
}

/* Build 92: the alpha callback culled an eligible atomic, so its
   opaque panels must stay culled too; suppress the End fallback
   that would otherwise resurrect them at ResetAfterRender. */
extern "C" void VitaPanelFusionAtomicCulled(void *atomicPtr)
{
    RpAtomic *atomic = (RpAtomic *)atomicPtr;
    if (!s_panelCtx.clump || RpAtomicGetClump(atomic) != s_panelCtx.clump)
        return;
    for (size_t i = 0; i < s_panelCtx.skip.size(); i++)
    {
        if (s_panelCtx.skip[i].first == atomic)
        {
            s_panelCtx.culled = true;
            return;
        }
    }
}

extern "C" void VitaPanelFusionBegin(void *clumpPtr, int vehicleType, int modelIndex)
{
    RpClump *clump = (RpClump *)clumpPtr;
    if (s_panelCtx.clump)
        VitaPanelFusionEnd(s_panelCtx.clump);
    /* Build 91: each Begin gate counted separately (type/alpha/
       distance), and the scan's rejection aggregates flushed even
       when fusion does not arm. */
    if (!clump || vehicleType != VEHICLE_TYPE_CAR)
    {
        VitaTraceAdd(VT_PANEL_REJ_TYPE, 1);
        return;
    }
    if (CVisibilityPlugins::GetClumpAlpha(clump) != 255)
    {
        VitaTraceAdd(VT_PANEL_REJ_ALPHA, 1);
        return;
    }
    if (gVehicleDistanceFromCamera >= CVisibilityPlugins::GetVehicleLod0Dist())
    {
        VitaTraceAdd(VT_PANEL_REJ_DIST, 1);
        return;
    }
    VitaTraceAdd(VT_PANEL_SCAN, 1);

    PanelScan scan;
    scan.root = RpClumpGetFrame(clump);
    RpClumpForAllAtomics(clump, PanelScanAtomicCB, &scan);
    VitaTraceAdd(VT_PANEL_REFS, (int32)scan.refs.size());
    VitaTraceAdd(VT_PANEL_REJ_CALLBACK, scan.rejCallback);
    VitaTraceAdd(VT_PANEL_REJ_DAMAGED, scan.rejDamaged);
    VitaTraceAdd(VT_PANEL_REJ_FRAME, scan.rejFrame);
    VitaTraceAdd(VT_PANEL_REJ_BITS_SIDE, scan.rejBitsSide);
    VitaTraceAdd(VT_PANEL_REJ_BITS_OTHER, scan.rejBitsOther);
    VitaTraceAdd(VT_PANEL_REJ_GEOM, scan.rejGeom);
    VitaTraceAdd(VT_PANEL_REJ_MESH_ALPHA, scan.rejMeshAlpha);
    VitaTraceAdd(VT_PANEL_REJ_MESH_ENVMAP2, scan.rejMeshEnvmap2);
    VitaTraceAdd(VT_PANEL_REJ_MESH_PRELIT, scan.rejMeshPrelit);
    VitaTraceAdd(VT_PANEL_REJ_MESH_BAD, scan.rejMeshBad);
    VitaTraceAdd(VT_PANEL_REJ_FRAME_MOVABLE, scan.rejFrameMovable);
    VitaTraceAdd(VT_PANEL_REJ_FRAME_VLODAM, scan.rejFrameVloDam);
    VitaTraceAdd(VT_PANEL_REJ_FRAME_IDOUT, scan.rejFrameIdOut);
    VitaTraceAdd(VT_PANEL_REJ_FRAME_NOCHASSIS, scan.rejFrameNoChassis);
    VitaTraceAdd(VT_PANEL_REJ_GEOM_NATIVE, scan.rejGeomNative);
    VitaTraceAdd(VT_PANEL_REJ_GEOM_MORPH, scan.rejGeomMorph);
    VitaTraceAdd(VT_PANEL_REJ_GEOM_MESHIDX, scan.rejGeomMeshIdx);
    VitaTraceAdd(VT_PANEL_REJ_GEOM_SIZE, scan.rejGeomSize);
    VitaTraceAdd(VT_PANEL_REJ_GEOM_OTHER, scan.rejGeomOther);
    /* build 93 sample: first 8 scanned vehicles that hit a frame or
       geometry rejection, one line each, so the log shows real frame
       names/ids and geometry flags instead of only aggregates */
    {
        static int32 s_panelSampleVehicles = 0;
        if (s_panelSampleVehicles < 8 && (scan.sampleFrame || scan.sampleGeom))
        {
            s_panelSampleVehicles++;
            VitaLog("panel-sample #%d model=%d refs=%d rejFrame=%d (movable=%d vloDam=%d "
                    "idOut=%d noChassis=%d) rejGeom=%d (native=%d morph=%d meshIdx=%d "
                    "size=%d other=%d) frameName=%s frameId=%d nearestId=%d frameReason=%d "
                    "geomFlags=0x%x meshFlags=0x%x geomMeshes=%d geomVerts=%d geomMorph=%d "
                    "geomReason=%d",
                    s_panelSampleVehicles, modelIndex, (int32)scan.refs.size(), scan.rejFrame,
                    scan.rejFrameMovable, scan.rejFrameVloDam, scan.rejFrameIdOut,
                    scan.rejFrameNoChassis, scan.rejGeom, scan.rejGeomNative, scan.rejGeomMorph,
                    scan.rejGeomMeshIdx, scan.rejGeomSize, scan.rejGeomOther,
                    scan.sampleFrame ? scan.sampleFrameName : "-", scan.sampleFrameId,
                    scan.sampleNearestId, scan.sampleFrameReason, scan.sampleGeomFlags,
                    scan.sampleMeshFlags, scan.sampleGeomMeshes, scan.sampleGeomVerts,
                    scan.sampleGeomMorph, scan.sampleGeomReason);
        }
    }
    if (scan.invalid)
    {
        VitaTraceAdd(VT_PANEL_REJ_INVALID, 1);
        return;
    }
    if (scan.refs.size() < 4)
    {
        VitaTraceAdd(VT_PANEL_REJ_REFS, 1);
        return;
    }
    uint64_t signature = PanelSignature(scan);

    int32 cacheIndex = -1;
    for (size_t i = 0; i < s_panelCaches.size(); i++)
    {
        if (s_panelCaches[i].clump == clump && s_panelCaches[i].modelIndex == modelIndex)
        {
            cacheIndex = (int32)i;
            break;
        }
    }
    if (cacheIndex < 0)
    {
        if (s_panelCaches.size() >= 64)
        {
            PanelFreeGroups(s_panelCaches[0]);
            s_panelCaches.erase(s_panelCaches.begin());
        }
        PanelCache cache;
        cache.clump = clump;
        cache.modelIndex = modelIndex;
        cache.signature = 0;
        cache.eligible = 0;
        cache.totalMeshes = 0;
        s_panelCaches.push_back(cache);
        cacheIndex = (int32)s_panelCaches.size() - 1;
    }
    PanelCache &cache = s_panelCaches[cacheIndex];
    if (cache.signature != signature)
    {
        PanelFreeGroups(cache);
        cache.signature = signature;
        if (!PanelBuildGroups(cache, scan))
        {
            cache.signature = 0;
            VitaTraceAdd(VT_PANEL_REJ_BUILD, 1);
            return;
        }
        VitaTraceAdd(VT_PANEL_CACHE_BUILD, 1);
    }
    else
    {
        cache.totalMeshes = scan.totalMeshes;
    }
    if (cache.eligible - (int32)cache.groups.size() < 2)
    {
        VitaTraceAdd(VT_PANEL_REJ_SAVING, 1);
        return;
    }

    s_panelCtx.clump = clump;
    s_panelCtx.cacheIndex = cacheIndex;
    s_panelCtx.drawn = false;
    s_panelCtx.culled = false;
    s_panelCtx.skip.clear();
    for (size_t i = 0; i < scan.refs.size(); i++)
    {
        RpAtomic *atomic = scan.refs[i].atomic;
        uint64_t bit = 1ull << scan.refs[i].meshIndex;
        bool found = false;
        for (size_t k = 0; k < s_panelCtx.skip.size(); k++)
        {
            if (s_panelCtx.skip[k].first == atomic)
            {
                s_panelCtx.skip[k].second |= bit;
                found = true;
                break;
            }
        }
        if (!found)
            s_panelCtx.skip.push_back(std::make_pair(atomic, bit));
    }
}

extern "C" void VitaPanelFusionEnd(void *clumpPtr)
{
    (void)clumpPtr;
    if (!s_panelCtx.clump)
        return;
    if (!s_panelCtx.drawn && !s_panelCtx.culled)
    {
        s_panelCtx.drawn = true;
        VitaTraceAdd(VT_PANEL_FALLBACK, 1);
        PanelDrawGroups(s_panelCaches[s_panelCtx.cacheIndex]);
    }
    s_panelCtx.clump = NULL;
    s_panelCtx.cacheIndex = -1;
    s_panelCtx.skip.clear();
}
#endif

void CCustomCarEnvMapPipeline::CustomPipeRenderCB(RwResEntry *repEntry, void *object, RwUInt8 type, RwUInt32 flags)
{
    RpAtomic *atomic = (RpAtomic *)object;
#if defined(PLATFORM_VITA)
    if (VitaInstrSampled()) VitaTraceAdd(VT_VEH_PIPE_ATOMIC, 1);
    uint64_t panelSkipMask = 0;
    bool panelAtomic = VitaPanelFusionAtomic(atomic, &panelSkipMask);
#endif
    RwInt32 numMeshes = PortPipeGetNumMeshes(repEntry);
    for (RwInt32 mesh = 0; mesh < numMeshes; mesh++)
    {
#if defined(PLATFORM_VITA)
        if (panelAtomic && mesh < 64 && (panelSkipMask & (1ull << mesh)))
            continue;
#endif
        RpMaterial *pMaterial = PortPipeGetMeshMaterial(repEntry, mesh);
#if defined(PLATFORM_VITA)
        if (!pMaterial)
            VitaTraceAdd(VT_RENDER_FAIL_VEH_NULL_MAT, 1);
        else if (VitaInstrSampled())
            VitaTraceAdd(VT_VEH_PIPE_MESH, 1);
#endif
#if defined(PLATFORM_VITA)
        /* build 95 vehsplit: opaque body out of the alpha pass */
        if (VitaVehMeshFilter != 0 && pMaterial)
        {
            bool meshAlpha = pMaterial->color.alpha < 255;
            if ((VitaVehMeshFilter == 1 && meshAlpha) ||
                (VitaVehMeshFilter == 2 && !meshAlpha))
                continue;
            VitaTraceAdd(meshAlpha ? VT_VEH_SPLIT_ALPHA_MESH
                                   : VT_VEH_SPLIT_OPAQUE_MESH, 1);
        }
#endif
        DrawMeshCtx ctx;
        ctx.repEntry = repEntry;
        ctx.mesh = mesh;
        ctx.flags = flags;
        DrawCarMaterial(pMaterial, atomic, flags, DrawMeshCB, &ctx);
    }
}

RxPipeline *CCustomCarEnvMapPipeline::CreateCustomD3D9ObjPipe()
{
    // PC D3D9: RxNodeDefinitionGetD3D9AtomicAllInOne's node with this render callback and a reinstance callback of its
    // own (RWMBR's node reinstances what's been locked itself). The vertices give the shader their second texture
    // coordinates, which the second env map reads
    return PortPipeCreateAtomicPipe(CUSTOM_CAR_ENVMAP_PIPE_ID, CustomPipeRenderCB, TRUE);
}

RwBool CCustomCarEnvMapPipeline::CreatePipe()
{
    ObjPipeline = CreateCustomD3D9ObjPipe();
    if (!ObjPipeline)
        return FALSE;

    // PC D3D9: IsEnvirinmentMappingSupprted, the device's caps for two texture stages, MULTIPLYADD and
    // BLENDFACTORALPHA, and specular Gouraud shading: the shaders have them all

    memset(&specularLight, 0, sizeof(specularLight));

    m_gEnvMapPipeMatDataPool = new CustomEnvMapPipeMaterialDataPool(NUM_ENVMAP_PIPE_MATERIAL_DATA, "CustomEnvMapPipeMatDataPool");
    m_gEnvMapPipeAtmDataPool = new CustomEnvMapPipeAtomicDataPool(NUM_ENVMAP_PIPE_ATOMIC_DATA, "CustomEnvMapPipeAtmDataPool");
    m_gSpecMapPipeMatDataPool = new CustomSpecMapPipeMaterialDataPool(NUM_SPECMAP_PIPE_MATERIAL_DATA, "CustomSpecMapPipeMaterialDataPool");

    return TRUE;
}

void CCustomCarEnvMapPipeline::DestroyPipe()
{
    delete m_gEnvMapPipeMatDataPool;
    m_gEnvMapPipeMatDataPool = NULL;

    delete m_gEnvMapPipeAtmDataPool;
    m_gEnvMapPipeAtmDataPool = NULL;

    delete m_gSpecMapPipeMatDataPool;
    m_gSpecMapPipeMatDataPool = NULL;

    if (ObjPipeline)
    {
        RxPipelineDestroy(ObjPipeline);
        ObjPipeline = NULL;
    }
}

// PC keeps CClouds::RenderHorizon in this file: it fills the specular pass's light from the directional light
void CClouds::RenderHorizon()
{
    memset(&specularLight, 0, sizeof(specularLight));

    RwMatrix *pMatrix = RwFrameGetMatrix(RpLightGetFrame(pDirect));
    CVector dir = pMatrix->at;
    dir.Normalise();
    specularLight.Direction.x = dir.x;
    specularLight.Direction.y = dir.y;
    specularLight.Direction.z = dir.z;

    // PC D3D9: also Type D3DLIGHT_DIRECTIONAL, Range 1000, Falloff 0, Attenuation0 1, which a directional light doesn't use
    // Fix from SilentPatch (MIT, by Silent; this part by aap): no diffuse or ambient from the specular light, as PC's
    // pipeline under GTA_FIXES (src/Game/Pipes/MBR/CustomCarEnvMapPipeline.cpp has the cause)
    specularLight.Diffuse.red = 0.0f;
    specularLight.Diffuse.green = 0.0f;
    specularLight.Diffuse.blue = 0.0f;
    specularLight.Diffuse.alpha = 1.0f;
    specularLight.Ambient.red = 0.0f;
    specularLight.Ambient.green = 0.0f;
    specularLight.Ambient.blue = 0.0f;
    specularLight.Ambient.alpha = 1.0f;
    specularLight.Specular.red = 0.65f;
    specularLight.Specular.green = 0.65f;
    specularLight.Specular.blue = 0.65f;
    specularLight.Specular.alpha = 1.0f;
}

// the material's MatFX environment map texture (its second pass's)
static RwTexture *GetFXMatEnvTexture(RpMaterial *pMaterial)
{
    if (!pMaterial)
        return NULL;

    rpMatFXMaterialData *pMaterialData = *MATFXMATERIALGETDATA(pMaterial);

    RwTexture *envTexture = pMaterialData->data[rpSECONDPASS].data.envMap.texture;
    return envTexture;
}

// PC sets the addressing before the filter mode, where Android sets the filter mode first
void CCustomCarEnvMapPipeline::SetFxEnvTexture(RpMaterial *pMaterial, RwTexture *fxTexture)
{
    CustomEnvMapPipeMaterialData *pData = DuplicateCustomEnvMapPipeMaterialData(ENVMAPPIPEDATAPTRPTR(pMaterial));
    if (!pData)
        return;

    // The arm order is the original's: libGTASA's rows have the test on 809, the GetFXMatEnvTexture arm straight after
    // it (810-820) and `pData->pEnvTexture = fxTexture;` on 825. (spl3, 2026-11-19) r15c gives the same code and DWARF
    // for either arm order, with or without the `== true`, so only that line order tells (Android's `if (fxTexture)`
    // first came from its own text, before wave 23 copied ours).
    // Accepted as readable (maintainer, 2026-11-24; was FAKEMATCH #1691).
    // the `== true` on the Delete test. With the test plain, the logging compiler weighs Delete at 69
    // against inlT 74 and cl inlines it; compared `== true` it's 86 and stays a call, as in the original. libGTASA's 812
    // has its two columns 27 apart (6 and 33), as the plain test gives; the bracket this needs makes them 28
    if (!fxTexture)
    {
        pData->pEnvTexture = GetFXMatEnvTexture(pMaterial);

        if ((pData->pEnvTexture == NULL || pData->GetfShininess() == 0.0f) == true)
        {
            m_gEnvMapPipeMatDataPool->Delete(pData);
            CustomEnvMapPipeMaterialData **ppData = ENVMAPPIPEDATAPTRPTR(pMaterial);
            *ppData = &fakeEnvMapPipeMatData;
            pData = *ppData;
        }
    }
    else
    {
        pData->pEnvTexture = fxTexture;
    }

    RwTexture *pTexture = pData->pEnvTexture;
    if (pTexture)
    {
        RwTextureSetAddressing(pTexture, rwTEXTUREADDRESSWRAP);
        RwTextureSetFilterMode(pTexture, rwFILTERLINEAR);
    }
}

RwTexture *CCustomCarEnvMapPipeline::GetFxEnvTexture(RpMaterial *pMaterial)
{
    CustomEnvMapPipeMaterialData *pData = ENVMAPPIPEDATAPTR(pMaterial);
    if (!pData)
        return NULL;

    return pData->pEnvTexture;
}

void CCustomCarEnvMapPipeline::SetFxEnvScale(RpMaterial *pMaterial, float envScaleX, float envScaleY)
{
    CustomEnvMapPipeMaterialData *pData = DuplicateCustomEnvMapPipeMaterialData(ENVMAPPIPEDATAPTRPTR(pMaterial));
    if (!pData)
        return;

    pData->SetfEnvScaleX(envScaleX);
    pData->SetfEnvScaleY(envScaleY);
}

float CCustomCarEnvMapPipeline::GetFxEnvScaleX(RpMaterial *pMaterial)
{
    CustomEnvMapPipeMaterialData *pData = ENVMAPPIPEDATAPTR(pMaterial);
    if (!pData)
        return 0.0f;

    return pData->GetfEnvScaleX();
}

float CCustomCarEnvMapPipeline::GetFxEnvScaleY(RpMaterial *pMaterial)
{
    CustomEnvMapPipeMaterialData *pData = ENVMAPPIPEDATAPTR(pMaterial);
    if (!pData)
        return 0.0f;

    return pData->GetfEnvScaleY();
}

void CCustomCarEnvMapPipeline::SetFxEnvTransScl(RpMaterial *pMaterial, float envTransX, float envTransY)
{
    CustomEnvMapPipeMaterialData *pData = DuplicateCustomEnvMapPipeMaterialData(ENVMAPPIPEDATAPTRPTR(pMaterial));
    if (!pData)
        return;

    pData->SetfEnvTransSclX(envTransX);
    pData->SetfEnvTransSclY(envTransY);
}

float CCustomCarEnvMapPipeline::GetFxEnvTransSclX(RpMaterial *pMaterial)
{
    CustomEnvMapPipeMaterialData *pData = ENVMAPPIPEDATAPTR(pMaterial);
    if (!pData)
        return 0.0f;

    return pData->GetfEnvTransSclX();
}

float CCustomCarEnvMapPipeline::GetFxEnvTransSclY(RpMaterial *pMaterial)
{
    CustomEnvMapPipeMaterialData *pData = ENVMAPPIPEDATAPTR(pMaterial);
    if (!pData)
        return 0.0f;

    return pData->GetfEnvTransSclY();
}

void CCustomCarEnvMapPipeline::SetFxEnvShininess(RpMaterial *pMaterial, float envShininess)
{
    CustomEnvMapPipeMaterialData *pData = DuplicateCustomEnvMapPipeMaterialData(ENVMAPPIPEDATAPTRPTR(pMaterial));
    if (pData)
        pData->SetfShininess(envShininess);
}

// Materials with the default settings share fakeEnvMapPipeMatData: one about to change gets its own copy from the pool
// first (and keeps the shared one if the pool is full)
CustomEnvMapPipeMaterialData *
CCustomCarEnvMapPipeline::DuplicateCustomEnvMapPipeMaterialData(CustomEnvMapPipeMaterialData **ppData)
{
    CustomEnvMapPipeMaterialData *pData = *ppData;

    if (pData == &fakeEnvMapPipeMatData)
    {
        // stored and tested through ppData: the callers that inline this test New's result in eax, then copy it
        *ppData = m_gEnvMapPipeMatDataPool->New();
        // PC returns early here, where Android's copies only if (pData)
        if (!*ppData)
            return NULL;
        pData = *ppData;
        *pData = fakeEnvMapPipeMatData;
    }

    return pData;
}

float CCustomCarEnvMapPipeline::GetFxEnvShininess(RpMaterial *pMaterial)
{
    CustomEnvMapPipeMaterialData *pData = ENVMAPPIPEDATAPTR(pMaterial);
    if (!pData)
        return 0.0f;

    return pData->GetfShininess();
}

void CCustomCarEnvMapPipeline::SetFxSpecTexture(RpMaterial *pMaterial, RwTexture *customTexture)
{
    CustomSpecMapPipeMaterialData *pData = SPECMAPPIPEDATAPTR(pMaterial);
    if (!pData)
        return;

    if (customTexture)
    {
        if (pData->pSpecularTexture)
        {
            RwTextureDestroy(pData->pSpecularTexture);
            pData->pSpecularTexture = NULL;
        }

        pData->pSpecularTexture = customTexture;
        RwTextureAddRef(customTexture);
    }

    RwTexture *pSpecTexture = pData->pSpecularTexture;
    if (pSpecTexture)
    {
        RwTextureSetAddressing(pSpecTexture, rwTEXTUREADDRESSWRAP);
        RwTextureSetFilterMode(pSpecTexture, rwFILTERLINEAR);
    }
}

RwTexture *CCustomCarEnvMapPipeline::GetFxSpecTexture(RpMaterial *pMaterial)
{
    CustomSpecMapPipeMaterialData *pData = SPECMAPPIPEDATAPTR(pMaterial);
    if (!pData)
        return NULL;

    return pData->pSpecularTexture;
}

void CCustomCarEnvMapPipeline::SetFxSpecSpecularity(RpMaterial *pMaterial, float specularity)
{
    CustomSpecMapPipeMaterialData *pData = SPECMAPPIPEDATAPTR(pMaterial);
    if (pData)
        pData->fSpecularity = specularity;
}

float CCustomCarEnvMapPipeline::GetFxSpecSpecularity(RpMaterial *pMaterial)
{
    CustomSpecMapPipeMaterialData *pData = SPECMAPPIPEDATAPTR(pMaterial);
    if (!pData)
        return 0.0f;

    return pData->fSpecularity;
}

RwBool CCustomCarEnvMapPipeline::RegisterPlugin()
{
    ms_envMapPluginOffset =
        RpMaterialRegisterPlugin(sizeof(CustomEnvMapPipeMaterialData *), rwID_CUSTOMENVMAPMATPLUGIN,
                                 pluginEnvMatConstructorCB, pluginEnvMatDestructorCB, pluginEnvMatCopyConstructorCB);
    if (ms_envMapPluginOffset < 0)
        return FALSE;

    if (RpMaterialRegisterPluginStream(rwID_CUSTOMENVMAPMATPLUGIN, pluginEnvMatStreamReadCB, pluginEnvMatStreamWriteCB,
                                       pluginEnvMatStreamGetSizeCB) < 0)
    {
        ms_envMapPluginOffset = -1;
        return FALSE;
    }

    SetCustomEnvMapPipeMaterialDataDefaults(&fakeEnvMapPipeMatData);

    ms_envMapAtmPluginOffset =
        RpAtomicRegisterPlugin(sizeof(CustomEnvMapPipeAtomicData *), rwID_CUSTOMENVMAPATMPLUGIN,
                               pluginEnvAtmConstructorCB, pluginEnvAtmDestructorCB, pluginEnvAtmCopyConstructorCB);
    if (ms_envMapAtmPluginOffset < 0)
        return FALSE;

    ms_specularMapPluginOffset =
        RpMaterialRegisterPlugin(sizeof(CustomSpecMapPipeMaterialData *), rwID_CUSTOMSPECMAPMATPLUGIN,
                                 pluginSpecMatConstructorCB, pluginSpecMatDestructorCB, pluginSpecMatCopyConstructorCB);
    if (ms_specularMapPluginOffset < 0)
        return FALSE;

    if (RpMaterialRegisterPluginStream(rwID_CUSTOMSPECMAPMATPLUGIN, pluginSpecMatStreamReadCB, pluginSpecMatStreamWriteCB,
                                       pluginSpecMatStreamGetSizeCB) < 0)
    {
        ms_specularMapPluginOffset = -1;
        return FALSE;
    }

    return TRUE;
}

void CCustomCarEnvMapPipeline::SetCustomEnvMapPipeMaterialDataDefaults(CustomEnvMapPipeMaterialData *pData)
{
    pData->SetfEnvScaleX(1.0f);
    pData->SetfEnvScaleY(1.0f);
    pData->SetfEnvTransSclX(1.0f);
    pData->SetfEnvTransSclY(1.0f);
    pData->SetfShininess(1.0f);
    pData->pEnvTexture = NULL;
    pData->nCurrentRenderFrame = 0;
}

void *CCustomCarEnvMapPipeline::pluginEnvMatConstructorCB(void *object, RwInt32 offsetInObject, RwInt32 sizeInObject)
{
    CustomEnvMapPipeMaterialData **ppData = (CustomEnvMapPipeMaterialData **)((uint8 *)object + offsetInObject);
    *ppData = &fakeEnvMapPipeMatData;
    return object;
}

void *CCustomCarEnvMapPipeline::pluginEnvMatDestructorCB(void *object, RwInt32 offsetInObject, RwInt32 sizeInObject)
{
    CustomEnvMapPipeMaterialData **ppData = (CustomEnvMapPipeMaterialData **)((uint8 *)object + offsetInObject);
    CustomEnvMapPipeMaterialData *pData = *ppData;

    if (pData != &fakeEnvMapPipeMatData && pData)
    {
        m_gEnvMapPipeMatDataPool->Delete(pData);
        *ppData = NULL;
        return object;
    }

    return object;
}

// Android's pointer locals, with an early return on a NULL source and New()'s result in a local of its own (colour,
// 2026-11-13). The local keeps pDstData's priority down (22-24 against 42 with New() assigned to pDstData), so pDstData
// is coloured after the parameters and its edi preference keeps them out of edi (the original pushes edi only round
// the memcpy); the early return's dstObject reference raises dstObject to offsetInObject's 30, and with the pointer
// locals dstObject's order wins the tie, so it takes ebx and offsetInObject ebp.
void *CCustomCarEnvMapPipeline::pluginEnvMatCopyConstructorCB(void *dstObject, const void *srcObject,
                                                              RwInt32 offsetInObject, RwInt32 sizeInObject)
{
    CustomEnvMapPipeMaterialData **ppSrcData = (CustomEnvMapPipeMaterialData **)((uint8 *)srcObject + offsetInObject);
    CustomEnvMapPipeMaterialData **ppDstData = (CustomEnvMapPipeMaterialData **)((uint8 *)dstObject + offsetInObject);

    CustomEnvMapPipeMaterialData *pSrcData = *ppSrcData;
    CustomEnvMapPipeMaterialData *pDstData = *ppDstData;

    if (!pSrcData)
        return dstObject;

    if (!pDstData)
    {
        // Accepted as readable (maintainer, 2026-11-24; was FAKEMATCH #2387).
        // pNew isn't in the original's DWARF (Android assigns New() to pDstData); it only keeps
        // pDstData's colouring priority down (see above)
        CustomEnvMapPipeMaterialData *pNew = m_gEnvMapPipeMatDataPool->New();
        *ppDstData = pNew;
        if (!pNew)
        {
            *ppDstData = &fakeEnvMapPipeMatData;
            return dstObject;
        }
        pDstData = pNew;
    }

    // original bug: sizeInObject is the plugin's slot, a pointer, so only the data's first 4 bytes are copied
    memcpy(pDstData, pSrcData, sizeInObject);
    return dstObject;
}

void CopyCustomEnvMapPipeMaterialDataDiskToMem(CustomEnvMapPipeMaterialDiskData *pDiskData,
                                                      CustomEnvMapPipeMaterialData *pMemData)
{
    pMemData->SetfEnvScaleX(pDiskData->fEnvScaleX);
    pMemData->SetfEnvScaleY(pDiskData->fEnvScaleY);
    pMemData->SetfEnvTransSclX(pDiskData->fEnvTransSclX);
    pMemData->SetfEnvTransSclY(pDiskData->fEnvTransSclY);
    pMemData->SetfShininess(pDiskData->fShininess);
    pMemData->pEnvTexture = pDiskData->pEnvTexture;
    pMemData->nCurrentRenderFrame = 0;
}

void CopyCustomEnvMapPipeMaterialDataMemToDisk(CustomEnvMapPipeMaterialData *pMemData,
                                                      CustomEnvMapPipeMaterialDiskData *pDiskData)
{
    pDiskData->fEnvScaleX = pMemData->GetfEnvScaleX();
    pDiskData->fEnvScaleY = pMemData->GetfEnvScaleY();
    pDiskData->fEnvTransSclX = pMemData->GetfEnvTransSclX();
    pDiskData->fEnvTransSclY = pMemData->GetfEnvTransSclY();
    pDiskData->fShininess = pMemData->GetfShininess();
    pDiskData->pEnvTexture = pMemData->pEnvTexture;
}

#if defined(__LP64__) || defined(_WIN64)
// The material plugin's DFF data is PC's 24 bytes (#4668): five floats and a 32-bit texture pointer, a value of the
// writing process that a read never uses as one. With 64-bit pointers CustomEnvMapPipeMaterialDiskData is 32 bytes,
// its pointer at offset 24, after the 24 the stream holds. So the 64-bit builds write PC's size, with the pointer's low
// dword where PC's was, as the i386 build does; a read leaves the pointer NULL (below).
#define ENVMAP_DISK_DATA_SIZE 24
static_assert(offsetof(CustomEnvMapPipeMaterialDiskData, pEnvTexture) == ENVMAP_DISK_DATA_SIZE,
              "the 64-bit layout puts the pointer after PC's 24 bytes");

static void PutPcEnvTexture(CustomEnvMapPipeMaterialDiskData *pDiskData)
{
    UInt32 texture = (UInt32)(u_native)pDiskData->pEnvTexture;
    memcpy((uint8 *)pDiskData + ENVMAP_DISK_DATA_SIZE - sizeof(texture), &texture, sizeof(texture));
}
#else
#define ENVMAP_DISK_DATA_SIZE sizeof(CustomEnvMapPipeMaterialDiskData)
static_assert(sizeof(CustomEnvMapPipeMaterialDiskData) == 24, "PC's layout");
#endif

// Android's text, without its tempDiskData.pEnvTexture = NULL before the read on 32-bit (PC reads the file's stale
// word there). With 64-bit pointers (#4659) the file's 24 bytes end before the pointer, at 24 as on arm64, so it is
// Android's: NULL, or the rest of the stack
RwStream *CCustomCarEnvMapPipeline::pluginEnvMatStreamReadCB(RwStream *stream, RwInt32 binaryLength, void *object,
                                                             RwInt32 offsetInObject, RwInt32 sizeInObject)
{
    CustomEnvMapPipeMaterialDiskData tempDiskData;

#if defined(__LP64__) || defined(_WIN64)
    tempDiskData.pEnvTexture = NULL;
#endif
    RwStreamRead(stream, &tempDiskData, binaryLength);

    CustomEnvMapPipeMaterialData **ppData = (CustomEnvMapPipeMaterialData **)((uint8 *)object + offsetInObject);

    CustomEnvMapPipeMaterialData tempData;
    CopyCustomEnvMapPipeMaterialDataDiskToMem(&tempDiskData, &tempData);

    if (IsCustomEnvMapPipeMaterialDataDefault(&tempData))
    {
        *ppData = &fakeEnvMapPipeMatData;
    }
    else
    {
        CustomEnvMapPipeMaterialData *pData = m_gEnvMapPipeMatDataPool->New();
        *ppData = pData;
        if (pData == NULL)
        {
            *ppData = &fakeEnvMapPipeMatData;
            return stream;
        }
        *pData = tempData;
    }

    return stream;
}

// (solo19, 2026-11-14) Two copies of the write, the second reached only when pData is NULL: cl knows pData is 0 there,
// pushes the 0 itself, and cross-jumps the two copies from the call on, which is the original's `push eax; jmp; push 0`
// round one call and one `add esp, 14h`. The original's line table says the same: RwStreamWrite (1229:3) and the
// `return stream;` (1232:3) are two tabs deep, inside the `if`, with tempData's block round the copy and the write; the
// copy after the `if` has no rows, as clang drops a path that passes NULL to the inlined copy. Every select form tried
// before (see the history of this comment) was one call with a `?:` argument, which cl folds.
RwStream *CCustomCarEnvMapPipeline::pluginEnvMatStreamWriteCB(RwStream *stream, RwInt32 binaryLength,
                                                              const void *object, RwInt32 offsetInObject,
                                                              RwInt32 sizeInObject)
{
    CustomEnvMapPipeMaterialData **ppData = (CustomEnvMapPipeMaterialData **)((uint8 *)object + offsetInObject);
    CustomEnvMapPipeMaterialData *pData = *ppData;
    CustomEnvMapPipeMaterialDiskData diskData;

    if (pData)
    {
        CustomEnvMapPipeMaterialData tempData;
        CopyCustomEnvMapPipeMaterialDataMemToDisk(pData, &diskData);
#if defined(__LP64__) || defined(_WIN64)
        PutPcEnvTexture(&diskData);
#endif
        RwStreamWrite(stream, &diskData, binaryLength);
        return stream;
    }

    // Accepted as readable (maintainer, 2026-11-24; was FAKEMATCH #2390).
    // the bytes need a second copy of the write on the NULL path, but not its spelling (an `else`,
    // or NULL for pData, compile the same). (spl3, 2026-11-19) Mobile's revision has one copy. Under r15c, every
    // two-copy spelling gives libGTASA's code, but the copies merge, so the arm's block has no code left, and tempData
    // goes with it. libGTASA declares tempData (1225) in a lexical block, which only a single copy keeps
    CopyCustomEnvMapPipeMaterialDataMemToDisk(pData, &diskData);
#if defined(__LP64__) || defined(_WIN64)
    PutPcEnvTexture(&diskData);
#endif
    RwStreamWrite(stream, &diskData, binaryLength);
    return stream;
}

RwInt32 CCustomCarEnvMapPipeline::pluginEnvMatStreamGetSizeCB(const void *object, RwInt32 offsetInObject,
                                                              RwInt32 sizeInObject)
{
    if (!object)
        return 0;

    return ENVMAP_DISK_DATA_SIZE;  // PC's 24 bytes on every target (above)
}

void CCustomCarEnvMapPipeline::SetCustomEnvMapPipeAtomicDataDefaults(CustomEnvMapPipeAtomicData *pData)
{
    pData->fOffsetU = 0.0f;
    pData->fPrevMapPosY = 0.0f;
    pData->fPrevMapPosX = 0.0f;
}

CustomEnvMapPipeAtomicData *CCustomCarEnvMapPipeline::AllocEnvMapPipeAtomicData(RpAtomic *pAtomic)
{
    CustomEnvMapPipeAtomicData **ppData = (CustomEnvMapPipeAtomicData **)((uint8 *)pAtomic + ms_envMapAtmPluginOffset);
    CustomEnvMapPipeAtomicData *pData = *ppData;

    // libGTASA's rows put New() and the store into *ppData on one line inside a block, then the test (1260-1261); the
    // store going only into *ppData keeps the inlined pData off New()'s eax, which CustomPipeRenderCB's ebx zero needs
    if (pData == NULL)
    {
        *ppData = m_gEnvMapPipeAtmDataPool->New();
        // The early return and the copy into pData are libGTASA's (#2981). Every return row is the closing brace's
        // (1271:1), which r15c gives only for a function with several returns: with one (`if (*ppData != NULL)
        // { pData = *ppData; ...}` or the copy after the test, then `return pData;`) the row moves to the return's
        // line. pData's location list is R1, then R2 from the store into *ppData, then R1: r15c gives that for this
        // text, and only R1 at the entry without the copy (`SetCustomEnvMapPipeAtomicDataDefaults(*ppData); return
        // *ppData;`). The rows can't tell `return NULL;` from `return pData;` there. On PC, 5d96f0 needs this exit:
        // the original's `jne; pop esi; ret` in New()'s NULL arm, with the stores at the branch target. Every
        // single-exit form puts the stores in the fall-through with `je` over them to one epilogue (0x3b bytes
        // against 0x40)
        if (*ppData == NULL)
            return NULL;
        pData = *ppData;
        SetCustomEnvMapPipeAtomicDataDefaults(pData);
    }

    return pData;
}

void *CCustomCarEnvMapPipeline::pluginEnvAtmConstructorCB(void *object, RwInt32 offsetInObject, RwInt32 sizeInObject)
{
    CustomEnvMapPipeAtomicData **ppData = (CustomEnvMapPipeAtomicData **)((uint8 *)object + offsetInObject);
    *ppData = NULL;
    return object;
}

void *CCustomCarEnvMapPipeline::pluginEnvAtmDestructorCB(void *object, RwInt32 offsetInObject, RwInt32 sizeInObject)
{
    CustomEnvMapPipeAtomicData **ppData = (CustomEnvMapPipeAtomicData **)((uint8 *)object + offsetInObject);
    CustomEnvMapPipeAtomicData *pData = *ppData;

    if (pData)
    {
        m_gEnvMapPipeAtmDataPool->Delete(pData);
        *ppData = NULL;
    }

    return object;
}

// As pluginEnvMatCopyConstructorCB (colour, 2026-11-13): with New()'s result in a local of its own, pDstData (24) is
// coloured after offsetInObject (26), whose pick then scores edi 1 for pDstData's memcpy copy and takes ebx; dstObject
// gets ebp, and edi is left to the memcpy. The same body inside `if (pSrcData) { ... }` matches too.
void *CCustomCarEnvMapPipeline::pluginEnvAtmCopyConstructorCB(void *dstObject, const void *srcObject,
                                                              RwInt32 offsetInObject, RwInt32 sizeInObject)
{
    CustomEnvMapPipeAtomicData **ppSrcData = (CustomEnvMapPipeAtomicData **)((uint8 *)srcObject + offsetInObject);
    CustomEnvMapPipeAtomicData **ppDstData = (CustomEnvMapPipeAtomicData **)((uint8 *)dstObject + offsetInObject);

    CustomEnvMapPipeAtomicData *pSrcData = *ppSrcData;
    CustomEnvMapPipeAtomicData *pDstData = *ppDstData;

    if (!pSrcData)
        return dstObject;

    if (!pDstData)
    {
        // Accepted as readable (maintainer, 2026-11-24; was FAKEMATCH #2387).
        // pNew isn't in the original's DWARF (Android assigns New() to pDstData); as in
        // pluginEnvMatCopyConstructorCB, it only keeps pDstData's colouring priority down
        CustomEnvMapPipeAtomicData *pNew = m_gEnvMapPipeAtmDataPool->New();
        *ppDstData = pNew;
        if (!pNew)
            return dstObject;
        pDstData = pNew;
    }

    // original bug: sizeInObject is the plugin's slot, a pointer, so only the data's first 4 bytes are copied
    memcpy(pDstData, pSrcData, sizeInObject);
    return dstObject;
}

void *CCustomCarEnvMapPipeline::pluginSpecMatConstructorCB(void *object, int offsetInObject, int sizeInObject)
{
    CustomSpecMapPipeMaterialData **ppExtData = SPECMAPPIPEDATAPTRPTR(object);
    *ppExtData = NULL;
    return object;
}

void *CCustomCarEnvMapPipeline::pluginSpecMatDestructorCB(void *object, int offsetInObject, int sizeInObject)
{
    CustomSpecMapPipeMaterialData **ppExtData = SPECMAPPIPEDATAPTRPTR(object);
    CustomSpecMapPipeMaterialData *pExtData = *ppExtData;

    if (pExtData)
    {
        if (pExtData->pSpecularTexture)
        {
            RwTextureDestroy(pExtData->pSpecularTexture);
            pExtData->pSpecularTexture = NULL;
        }

        m_gSpecMapPipeMatDataPool->Delete(pExtData);
        *ppExtData = NULL;
    }

    return object;
}

void *CCustomCarEnvMapPipeline::pluginSpecMatCopyConstructorCB(void *dstObject, const void *srcObject,
                                                               int offsetInObject, int sizeInObject)
{
    CustomSpecMapPipeMaterialData *pSrcData = SPECMAPPIPEDATAPTR(srcObject);
    CustomSpecMapPipeMaterialData **ppDstData = SPECMAPPIPEDATAPTRPTR(dstObject);
    CustomSpecMapPipeMaterialData *pDstData = *ppDstData;

    if (pSrcData)
    {
        if (!pDstData)
        {
            pDstData = m_gSpecMapPipeMatDataPool->New();
            *ppDstData = pDstData;
            if (!pDstData)
                return dstObject;
        }

        pDstData->fSpecularity = pSrcData->fSpecularity;
        pDstData->pSpecularTexture = pSrcData->pSpecularTexture;
        if (pDstData->pSpecularTexture)
            RwTextureAddRef(pDstData->pSpecularTexture);
    }

    return dstObject;
}

// a return after the texture's block and one after the specularity's: that keeps pStream in ebx and the slot in esi,
// as the original does
RwStream *CCustomCarEnvMapPipeline::pluginSpecMatStreamReadCB(RwStream *pStream, RwInt32 len, void *pData,
                                                              RwInt32 offset, RwInt32 size)
{
    CustomSpecMapPipeMaterialData **ppExtData = SPECMAPPIPEDATAPTRPTR(pData);
    CustomSpecMapPipeMaterialData *pExtData;

    CustomSpecMapPipeMaterialDiskData diskData;
    RwStreamRead(pStream, &diskData, len);

    if (diskData.fSpecularity != 0.0f)
    {
        RwTexture *specTex = RwTextureRead(diskData.cName, NULL);
        if (specTex)
        {
            pExtData = m_gSpecMapPipeMatDataPool->New();
            *ppExtData = pExtData;
            if (pExtData)
            {
                pExtData->pSpecularTexture = specTex;
                pExtData->fSpecularity = diskData.fSpecularity;
            }
            return pStream;
        }
        return pStream;
    }

    return pStream;
}

RwStream *CCustomCarEnvMapPipeline::pluginSpecMatStreamWriteCB(RwStream *pStream, RwInt32 len, const void *pData,
                                                               RwInt32 offset, RwInt32 size)
{
    CustomSpecMapPipeMaterialData *pExtData = SPECMAPPIPEDATAPTR(pData);
    CustomSpecMapPipeMaterialDiskData diskData = {0.0f};

    if (pExtData)
    {
        diskData.fSpecularity = pExtData->fSpecularity;
        if (pExtData->pSpecularTexture)
            strncpy(diskData.cName, pExtData->pSpecularTexture->name, sizeof(diskData.cName));
    }

    RwStreamWrite(pStream, &diskData, len);

    return pStream;
}

RwInt32 CCustomCarEnvMapPipeline::pluginSpecMatStreamGetSizeCB(const void *pData, RwInt32 offset, RwInt32 size)
{
    // unused, as in the original: libGTASA's DWARF has it on a line of its own, and the offset's load (the test's) has
    // that line's row, so it comes before the test. The -1 goes last, as cl's select adds the value written second
    CustomSpecMapPipeMaterialData *pExtData = SPECMAPPIPEDATAPTR(pData);

    if (ms_specularMapPluginOffset != -1)
        return sizeof(CustomSpecMapPipeMaterialDiskData);
    else
        return -1;
}
