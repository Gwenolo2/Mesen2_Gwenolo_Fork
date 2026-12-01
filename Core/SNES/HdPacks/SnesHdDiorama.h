#pragma once
// Diorama SNES (doc 59) : les balises diorama du snes_hires.txt sont lues par le chargeur NES (memes regles, meme syntaxe,
// HdPackLoader::ParseForeignDioramaLine) dans un HdPackData a part ; les conditions [A&!B] du SNES y sont branchees par un
// adaptateur (SnesHdDioCondition). Balises propres au SNES : <DioramaLayer> (BG -> couche) et <DioramaSprites> (sprites -> couche).
#include "pch.h"
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include "NES/HdPacks/HdData.h"
#include "SNES/HdPacks/SnesHdData.h"
#include "Shared/HdWatchExpr.h"

// Condition NES qui evalue une liste de conditions SNES a l'echelle de l'image (sans position ni tile)
struct SnesHdDioCondition : public HdPackCondition
{
	std::vector<SnesHdPackCondition*> Conds;

	SnesHdDioCondition()
	{
		Name = "snes"; // jamais '!' : la negation est portee par les conditions SNES ("!nom")
		// CheckCondition refuse un ecran nul : l'adaptateur n'en a pas besoin, on lui donne un pointeur non nul jamais lu
		Initialize(reinterpret_cast<HdScreenInfo*>(this), nullptr);
	}
	HdPackConditionType GetConditionType() override { return HdPackConditionType::MemoryCheck; }
	string GetConditionName() override { return "snes"; }
	string ToString() override { return "[snes]"; }

protected:
	bool InternalCheckCondition(int, int, HdPpuTileInfo*) override
	{
		for(SnesHdPackCondition* c : Conds) { if(!c->CheckCondition(0, 0, nullptr)) return false; }
		return true;
	}
};

// Cible d'une source : 0..3 = L0..L3, 4 = couche fixe (a plat devant la scene, ex. HUD), 5 = retiree de l'image
constexpr int SnesHdDioFixed = 4;
constexpr int SnesHdDioOff = 5;

// <DioramaLayer>bgN,layer=K|fixed|off[,prio=0|1] : BG N (1..4) -> couche ; prio = bit de priorite des tiles (sans prio : les deux)
struct SnesHdDioLayerRule
{
	int Bg = 0;      // 0..3
	int Prio = -1;   // -1 toutes, 0 normale, 1 haute
	int Layer = 2;
	std::vector<SnesHdPackCondition*> Conditions;
};

// <DioramaSprites>layer=K|fixed|off[,prio=0..3] : sprites (priorite OAM, sans prio : toutes) -> couche
struct SnesHdDioSpriteRule
{
	int Prio = -1;   // -1 toutes, 0..3
	int Layer = 3;
	std::vector<SnesHdPackCondition*> Conditions;
};

struct SnesHdDiorama
{
	HdPackData Data;                                          // regles diorama (format NES)
	HdPackData M7Sky;                                         // <m7skybox> (Mode 7, <m7world>) : regles lues comme <DioramaSkybox>
	std::vector<std::unique_ptr<SnesHdDioCondition>> Conds;   // adaptateurs (proprietaires)
	std::unordered_map<std::string, HdPackCondition*> ByName; // conditions nommees, pour until= (etapes suivantes)
	std::vector<SnesHdDioLayerRule> LayerRules;
	std::vector<SnesHdDioSpriteRule> SpriteRules;
	// <DioramaDepth>opts{ <tile>HASH[,palette]... } : tiles rattachees a un groupe de profondeur (resolues sur les tiles en fin de chargement)
	struct DepthTile { uint64_t Hash = 0; bool AnyPalette = true; uint32_t Palette = 0; int Group = 0; };
	std::vector<DepthTile> DepthTiles;
	// <DioramaShadow>opts{ <tile>HASH... } : tiles qui projettent une ombre (Group = numero de regle 1..255, resolu sur les tiles)
	std::vector<DepthTile> ShadowTiles;
	// [cond]<DioramaShadow>tile=HASH|*[,palette=N|*],opts : regle evaluee a chaque image (sprites seulement)
	struct ShadowKey { uint64_t Hash = 0; bool AnyTile = false; bool AnyPalette = true; uint32_t Palette = 0; int Rule = 0; std::vector<SnesHdPackCondition*> Conditions; };
	std::vector<ShadowKey> ShadowKeys;
	// <DioramaSprites>tile=HASH[,palette],layer=... ou bloc <DioramaSprites>layer=...{ <tile>HASH... } : sprite precis -> couche
	struct SpriteTileRule { uint64_t Hash = 0; bool AnyPalette = true; uint32_t Palette = 0; int Layer = 3; std::vector<SnesHdPackCondition*> Conditions; };
	std::vector<SpriteTileRule> SpriteTileRules;
	std::vector<std::vector<int>> SprSlots; // par tile concernee : indices des regles (ordre du fichier), resolu en fin de chargement
	bool GroupStand[8] = {};
	bool GroupRamp[8] = {};  // <DioramaDepth>...,ramp=on : en topDown, chaque pixel du groupe prend une hauteur qui relie les niveaux voisins (murs, escaliers) // <DioramaDepth>...,stand=on : en topDown, les silhouettes du groupe sont debout a leurs pieds (comme les sprites)
	// <DioramaLight>tile=HASH[,palette=N|*],... : lumiere attachee a une tile de sprite (hash SNES) ; Rule = indice dans Data.DioramaLightRules
	// HMir / VMir : [hmirror] / [!hmirror] (et vmirror) de la ligne, evalues tile par tile : 1 = tile retournee, 0 = non retournee, -1 = les deux
	struct LightTileKey { int Rule = 0; uint64_t Hash = 0; bool AnyPalette = true; uint32_t Palette = 0; int8_t HMir = -1, VMir = -1; };
	// <Tile2Obj> / <Sprite2Obj> (etape 3b-2) : hashs SNES de chaque regle (meme indice que Data.Tile2ObjRules / Data.Sprite2ObjRules).
	// Tile2Obj : Hashes = motif dans l'ordre de lecture (grid=CxL) ; Sprite2Obj : toutes les tiles du personnage. HMir / VMir comme LightTileKey.
	struct ObjTileKey { std::vector<uint64_t> Hashes; bool AnyPalette = true; uint32_t Palette = 0; int8_t HMir = -1, VMir = -1; };
	std::vector<ObjTileKey> T2oKeys, S2oKeys;
	std::vector<LightTileKey> LightTiles;
	std::vector<std::pair<int, int>> DebugPx; // <Diorama>...,debugpixel=X:Y|X:Y : sources relevees a ces pixels SNES (journal, avec debuglayers=on)
	bool RowCache = true;       // <Diorama>...,rowcache=off : couches reconstruites entierement a chaque image (comparaison)
	bool DebugRamp = false;     // <Diorama>...,debugramp=on : murs ramp=on teintes selon le calcul (bleu colonne, vert ligne, rouge distances) et la hauteur
	bool DebugMaterial = false; // <Diorama>...,debugmaterial=on : materiaux <setTexture> affiches en couleur (normale) + journal
	bool DebugSprite = false; // <Diorama>...,debugpixel=sprite : sol et pente autour des pieds de la 1re silhouette, a chaque image
	bool DebugLayers = false; // <Diorama>...,debuglayers=on : couches teintees (L0 rouge, L1 vert, L2 bleu, L3 jaune, groupes magenta, fixe cyan) + journal
	bool Async = false;   // <Diorama>...,async=on : relecture GPU decalee d'une image (gain de temps, une image de retard)
	int RefBg = 0;        // <Diorama>...,ref=bgN : BG de reference du repere du monde (0..3 = BG1..BG4)
	HdWatchExpr RefX, RefY; // <Diorama>...,refx=$expr,refy=$expr : repere depuis la RAM (remplace ref=bgN sur cet axe)

	HdPackCondition* MakeCond(const std::vector<SnesHdPackCondition*>& conds)
	{
		auto c = std::make_unique<SnesHdDioCondition>();
		c->Conds = conds;
		HdPackCondition* p = c.get();
		Conds.push_back(std::move(c));
		return p;
	}
};
