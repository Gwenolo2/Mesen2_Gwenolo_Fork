#include "pch.h"
#include <vector>
#include <algorithm>
#include <thread>
#include <chrono>
#include <atomic>
#include <cmath>
#include <cstdio>
#include "SNES/HdPacks/SnesHdVideoFilter.h"
#include "SNES/HdPacks/SnesHdPackLoader.h"
#include "SNES/HdPacks/SnesHdMode7Camera.h"
#include "SNES/HdPacks/SnesHdGpu.h"
#include "SNES/SnesConsole.h"
#include "SNES/SnesPpu.h"
#include "Shared/Emulator.h"
#include "Shared/EmuSettings.h"
#include "Shared/MessageManager.h"

#include "Shared/pl_mpeg.h"
#include "Utilities/FolderUtilities.h"
#include "Shared/Audio/SoundMixer.h"


//-----------------------------------------------------------------------------------------
// Ajoute la duree de vie du minuteur (en ms) a un compteur de passe
// Duree totale de ApplyFilter et temps d'attente depuis la fin de l'image precedente (RAII : couvre les retours anticipes)
struct SnesHdFrameTimer
{
	double& Total;
	double& Idle;
	std::chrono::steady_clock::time_point& LastEnd;
	bool& HasLastEnd;
	std::chrono::steady_clock::time_point T0;
	SnesHdFrameTimer(double& total, double& idle, std::chrono::steady_clock::time_point& lastEnd, bool& hasLastEnd)
		: Total(total), Idle(idle), LastEnd(lastEnd), HasLastEnd(hasLastEnd), T0(std::chrono::steady_clock::now())
	{
		if(HasLastEnd) Idle += std::chrono::duration<double, std::milli>(T0 - LastEnd).count();
	}
	~SnesHdFrameTimer()
	{
		const auto t1 = std::chrono::steady_clock::now();
		Total += std::chrono::duration<double, std::milli>(t1 - T0).count();
		LastEnd = t1;
		HasLastEnd = true;
	}
};

struct SnesHdPassTimer
{
	double& Acc;
	std::chrono::steady_clock::time_point T0;
	explicit SnesHdPassTimer(double& acc) : Acc(acc), T0(std::chrono::steady_clock::now()) {}
	~SnesHdPassTimer() { Acc += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - T0).count(); }
};

SnesHdVideoFilter::SnesHdVideoFilter(Emulator* emu) : SnesDefaultVideoFilter(emu)
{
	// Threads crees une seule fois : coeurs - 2 (emulation + systeme), borne a [1, 8], appelant compris
	_pool.Start(std::clamp((int)std::thread::hardware_concurrency() - 2, 1, 8));
}


//----------------------------------------------------------------------------------------

// ============================================================================
// FORMAT LARGE 16:9 (v1 : Mode 7 seulement, largeur constante)
// ============================================================================
// Lecture atomique du pack actif : LoadHdPack l'ecrit depuis le thread emulation, le filtre le lit depuis le thread video.
static std::shared_ptr<SnesHdPackData> SnesHdSnapshotActivePack()
{
	return std::atomic_load(&SnesHdPackLoader::ActivePack);
}

// Mode effectif : 0 = off, 1 = bandes 16:9 actives.
static uint8_t GetEffectiveWidescreenMode(Emulator* emu)
{
	auto pack = SnesHdSnapshotActivePack();
	WidescreenSetting setting = emu->GetSettings()->GetSnesConfig().Widescreen;
	if(setting == WidescreenSetting::Off) return 0;
	if(setting == WidescreenSetting::Mode7) return 1;
	if(pack) return pack->WidescreenMode ? 1 : 0;
	return 0;
}

// Extension de chaque cote (en pixels SNES) pour atteindre 16:9.
// Pixels SNES 8:7 : 256x224 = 4:3.
static uint32_t GetWidescreenExt(uint32_t width, uint32_t height)
{
	double targetWidth = (double)height * (16.0 / 9.0) * (7.0 / 8.0);
	double extra = (targetWidth - (double)width) / 2.0;
	return extra > 0.0 ? (uint32_t)(extra + 0.5) : 0;
}

static uint32_t GetWidescreenExtForFrame(Emulator* emu, const FrameInfo& base, const OverscanDimensions& ov, bool stretch)
{
	if(GetEffectiveWidescreenMode(emu) == 0) return 0;
	uint32_t w = stretch ? (base.Width - ov.Left - ov.Right) : base.Width;
	uint32_t h = stretch ? (base.Height - ov.Top - ov.Bottom) : base.Height;
	return GetWidescreenExt(w, h);
}

uint32_t SnesHdVideoFilter::GetWidescreenExtraWidth()
{
	auto pack = SnesHdSnapshotActivePack();
	if(!pack) return 0;
	return GetWidescreenExtForFrame(_emu, _baseFrameInfo, GetOverscan(), pack->OverscanStretch);
}

//----------------------------------------------------------------------------------------

FrameInfo SnesHdVideoFilter::GetFrameInfo()
{
	auto pack = SnesHdSnapshotActivePack();
	static bool frameLog = false;
	/*if(!frameLog) {
		MessageManager::Log("[HD TRACE 2.5] GetFrameInfo a pris le relais pour l'affichage !");
		frameLog = true;
	}
	*/

	_sdFrameInfo = SnesDefaultVideoFilter::GetFrameInfo();
	FrameInfo info = _sdFrameInfo;

	if(pack) {
		uint32_t scale = pack->Scale;
		bool stretch = pack->OverscanStretch;

		if(pack->HasOverscanConfig && !stretch) {
			// Mode No-Stretch : we keep native geometry 
			_sdFrameInfo = _baseFrameInfo;
			info.Width = _baseFrameInfo.Width * scale;
			info.Height = _baseFrameInfo.Height * scale;
		} else {
			info.Width *= scale;
			info.Height *= scale;
		}

		// Bandes 16:9 de chaque cote
		uint32_t wsExtInfo = GetWidescreenExtForFrame(_emu, _baseFrameInfo, GetOverscan(), stretch);
		info.Width += 2 * wsExtInfo * scale;
	}
	return info;
}
//-------------------------------------------------------------------------

// ============================================================================
// IMPLEMENTATION DE LA REGLE DE Z-INDEX
// ============================================================================
bool SnesHdLayerOrderRule::MatchesCondition(int x, int y, SnesHdPixelData* tile)
{
	for(auto cond : Conditions) {
		if(!cond->CheckCondition(x, y, tile)) {
			return false;
		}
	}
	return true;
}


//---------------------------------------------------------------------------------------------------------------
//---------------------------------------------------------------------------------------------------------------
//---------------------------------------------------------------------------------------------------------------
// MODE 7 HD : chaine de mipmaps COMPLETE (jusqu'a 1x1), construite une seule fois par image.
// Convention : le niveau 0 est Bitmap->PixelData (pas de copie, l'image peut faire 1 Go en scale 16) ;
// Mipmaps[0] reste vide, Mipmaps[i] = niveau i (dimension mapDim >> i).
// Reduction 2x2 ponderee par l'alpha (evite les franges sombres autour des zones transparentes).
//---------------------------------------------------------------------------------------------------------------
void BuildMode7MipChain(SnesHdPackBitmapInfo* bmp, uint32_t mapDim)
{
	if(!bmp->Mipmaps.empty()) return;
	bmp->Mipmaps.emplace_back(); // niveau 0 = PixelData

	if(bmp->Width != mapDim || bmp->Height != mapDim || (mapDim & (mapDim - 1)) != 0 ||
	   bmp->PixelData.size() < (size_t)mapDim * mapDim) {
		MessageManager::Log("[HD-MODE7] Image " + bmp->PngName + " : dimensions inattendues, mipmaps desactives.");
		return;
	}

	uint32_t prevDim = mapDim;
	const uint32_t* prev = bmp->PixelData.data();
	while(prevDim > 1) {
		uint32_t dim = prevDim / 2;
		std::vector<uint32_t> mip((size_t)dim * dim, 0);
		for(uint32_t my = 0; my < dim; my++) {
			const uint32_t* row0 = prev + (size_t)(my * 2) * prevDim;
			const uint32_t* row1 = row0 + prevDim;
			for(uint32_t mx = 0; mx < dim; mx++) {
				uint32_t p[4] = { row0[mx * 2], row0[mx * 2 + 1], row1[mx * 2], row1[mx * 2 + 1] };
				uint32_t sumA = 0, r = 0, g = 0, b = 0;
				for(uint32_t q : p) {
					uint32_t a = q >> 24;
					sumA += a;
					r += ((q >> 16) & 0xFF) * a;
					g += ((q >> 8) & 0xFF) * a;
					b += (q & 0xFF) * a;
				}
				if(sumA > 0) {
					mip[(size_t)my * dim + mx] = ((sumA / 4) << 24) | ((r / sumA) << 16) | ((g / sumA) << 8) | (b / sumA);
				}
			}
		}
		bmp->Mipmaps.push_back(std::move(mip));
		prev = bmp->Mipmaps.back().data();
		prevDim = dim;
	}
	MessageManager::Log("[HD-MODE7] " + bmp->PngName + " : " + std::to_string(bmp->Mipmaps.size()) + " niveaux de mipmap.");
}

//---------------------------------------------------------------------------------------------------------------
// MODE 7 HD : mipmaps d'une tile individuelle (<m7tiles>). La tile (8*Scale pixels de cote, a la
// position X,Y de son atlas) est extraite puis reduite par 2 jusqu'a 1x1. Construit une seule fois.
//---------------------------------------------------------------------------------------------------------------
void BuildMode7TileMips(SnesHdMode7Image* img)
{
	if(!img || !img->TileMips.empty() || !img->Bitmap || img->Bitmap->PixelData.empty()) return;
	const SnesHdPackBitmapInfo* bmp = img->Bitmap;
	uint32_t dim = 8 * img->Scale;
	std::vector<uint32_t> lvl((size_t)dim * dim, 0);
	for(uint32_t y = 0; y < dim; y++) {
		uint32_t sy = (uint32_t)img->Y + y;
		if(sy >= bmp->Height) continue;
		for(uint32_t x = 0; x < dim; x++) {
			uint32_t sx = (uint32_t)img->X + x;
			if(sx < bmp->Width) lvl[(size_t)y * dim + x] = bmp->PixelData[(size_t)sy * bmp->Width + sx];
		}
	}
	img->TileMips.push_back(std::move(lvl));
	while(dim > 1 && (dim % 2) == 0) {
		uint32_t nd = dim / 2;
		const std::vector<uint32_t>& prev = img->TileMips.back();
		std::vector<uint32_t> mip((size_t)nd * nd, 0);
		for(uint32_t my = 0; my < nd; my++) {
			for(uint32_t mx = 0; mx < nd; mx++) {
				uint32_t p[4] = { prev[(size_t)(my * 2) * dim + mx * 2], prev[(size_t)(my * 2) * dim + mx * 2 + 1],
									  prev[(size_t)(my * 2 + 1) * dim + mx * 2], prev[(size_t)(my * 2 + 1) * dim + mx * 2 + 1] };
				uint32_t sumA = 0, r = 0, g = 0, b = 0;
				for(uint32_t q : p) { uint32_t a = q >> 24; sumA += a; r += ((q >> 16) & 0xFF) * a; g += ((q >> 8) & 0xFF) * a; b += (q & 0xFF) * a; }
				if(sumA > 0) mip[(size_t)my * nd + mx] = ((sumA / 4) << 24) | ((r / sumA) << 16) | ((g / sumA) << 8) | (b / sumA);
			}
		}
		img->TileMips.push_back(std::move(mip));
		dim = nd;
	}
}

static std::atomic<uint32_t> SnesHdPerspectiveDrawn{0}; // diagnostic <2DPerspective>

// <m7world> eclaire par la carte graphique : la passe GPU des modeles part avant le calcul des lumieres et de la carte des sprites
// de l'image ; elle utilise ceux de l'image precedente (vues 0 et 1). Sprites : colonne du centre, ligne des pieds, demi-largeur
// (pixels SNES de l'image recadree) ; reprojetes avec la camera de l'image en cours (les karts restent au meme endroit de l'ecran).
struct SnesHdM7LitCache
{
	bool Ok = false;
	float Sun[3] = { 0.0f, 0.0f, 1.0f }, SunI = 0.5f, SunRGB[3] = { 1.0f, 1.0f, 1.0f };
	std::vector<SnesHdGpuLight> Lights; // U, V absolus (texels de la carte)
	std::vector<float> Feet;            // 3 flottants par sprite au sol
};
static SnesHdM7LitCache s_m7Lit[2];

// <m7model> / <m7light> tile=H1|H2|.. : centres (texels de la carte) des blocs de cases portant une de ces tiles.
// block > 0 : carres de block x block cases (blocs colles separes) ; sinon cases voisines (8 directions) = un bloc.
static void SnesHdM7TileBlocks(const std::vector<uint32_t>& cellHash, const std::vector<uint32_t>& hashes, int block, std::vector<std::pair<double, double>>& out)
{
	out.clear();
	if(cellHash.size() != 128 * 128 || hashes.empty()) return;
	std::vector<uint8_t> mark(cellHash.size(), 0);
	bool any = false;
	for(size_t c = 0; c < cellHash.size(); c++) {
		if(!cellHash[c]) continue;
		for(uint32_t h : hashes) { if(cellHash[c] == h) { mark[c] = 1; any = true; break; } }
	}
	if(!any) return;
	if(block > 0) {
		for(int c0 = 0; c0 < 128 * 128; c0++) {
			if(mark[(size_t)c0] != 1) continue;
			const int cx = c0 % 128, cy = c0 / 128;
			bool full = cx + block <= 128 && cy + block <= 128;
			for(int j = 0; j < block && full; j++) for(int i = 0; i < block && full; i++) full = mark[(size_t)(cy + j) * 128 + (size_t)(cx + i)] == 1;
			if(!full) { mark[(size_t)c0] = 2; continue; }
			for(int j = 0; j < block; j++) for(int i = 0; i < block; i++) mark[(size_t)(cy + j) * 128 + (size_t)(cx + i)] = 2;
			out.push_back({ (double)(cx * 8) + block * 4.0, (double)(cy * 8) + block * 4.0 });
		}
		return;
	}
	std::vector<int> stk;
	for(size_t c0 = 0; c0 < mark.size(); c0++) {
		if(mark[c0] != 1) continue;
		double su = 0, sv = 0; int n = 0;
		stk.clear(); stk.push_back((int)c0); mark[c0] = 2;
		while(!stk.empty()) {
			const int c = stk.back(); stk.pop_back();
			const int cx = c % 128, cy = c / 128;
			su += cx * 8 + 4; sv += cy * 8 + 4; n++;
			for(int dy = -1; dy <= 1; dy++) {
				for(int dx = -1; dx <= 1; dx++) {
					const int nx = cx + dx, ny = cy + dy;
					if((dx == 0 && dy == 0) || nx < 0 || ny < 0 || nx >= 128 || ny >= 128) continue;
					const size_t nc = (size_t)ny * 128 + (size_t)nx;
					if(mark[nc] == 1) { mark[nc] = 2; stk.push_back((int)nc); }
				}
			}
		}
		if(n > 0) out.push_back({ su / n, sv / n });
	}
}
// [HD-PASS] detail de la composition : temps cumule des coeurs par type de tache (microsecondes), 12 = <m7tiles> floor=off
static std::atomic<int64_t> s_cmpUs[13];
struct SnesHdCmpTimer
{
	int Slot; std::chrono::steady_clock::time_point T0;
	explicit SnesHdCmpTimer(int slot) : Slot(slot) { if(Slot >= 0) T0 = std::chrono::steady_clock::now(); }
	~SnesHdCmpTimer() { if(Slot >= 0) s_cmpUs[Slot] += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - T0).count(); }
};
static std::vector<uint8_t> s_m7WorldPx; // pixels de <m7world> eclaires par la carte graphique (la passe d'eclairage du filtre les evite)

void SnesHdVideoFilter::ApplyFilter(uint16_t* ppuOutputBuffer)
{
	_framePack = SnesHdSnapshotActivePack();
	static bool buildLogged = false;
	if(!buildLogged) { buildLogged = true; MessageManager::Log("[HD-BUILD] SnesHdVideoFilter compile : " __DATE__ " " __TIME__); }
	static bool filterLog = false;
	SnesHdFrameTimer frameTm(_filterMs, _idleMs, _lastEnd, _hasLastEnd);
	const auto tPrep0 = std::chrono::steady_clock::now();
	auto msSince = [](std::chrono::steady_clock::time_point t) {
		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
	};

	// Structure pour mémoriser TOUTES les tuiles HD à "déplier"
	struct ExpandedTile
	{
		SnesHdPackTileInfo* Tile;
		int startX;
		int startY;
		uint8_t zIndex;
		bool hFlip;
		bool vFlip;
		uint16_t baseColor;
		uint8_t oamIndex;
	};
	std::vector<ExpandedTile> tilesToExpand;

    // [fork SNES] <setVariable> (doc 57) : valeur courante de chaque variable, la derniere regle vraie gagne
    if(_framePack) {
        static int varLogs = 0;
        for(auto& var : _framePack->Variables) {
            var->Current = -1;
            for(const SnesHdVariable::Rule& r : var->Rules) {
                bool ok = true;
                for(auto* c : r.Conditions) { if(!c->CheckCondition(0, 0, nullptr)) { ok = false; break; } }
                if(ok) var->Current = r.ValueIndex;
            }
            if(var->Current != var->LoggedValue) {
                if(varLogs < 60) {
                    varLogs++;
                    MessageManager::Log("[HD-VAR] $" + var->Name + " = " + (var->Current >= 0 ? var->Values[var->Current] : std::string("(aucune)")));
                }
                var->LoggedValue = var->Current;
            }
        }
    }

	if(!_framePack) {
		SnesDefaultVideoFilter::ApplyFilter(ppuOutputBuffer);
		return;
	}

	uint32_t scale = _framePack->Scale;
	uint32_t* out = GetOutputBuffer();


	OverscanDimensions overscan = GetOverscan();
	bool stretch = _framePack->OverscanStretch;

	// Dimensions de la zone active utile (tronquée par l'overscan)
	uint32_t cropWidth = _baseFrameInfo.Width - overscan.Left - overscan.Right;
	uint32_t cropHeight = _baseFrameInfo.Height - overscan.Top - overscan.Bottom;

	// Dimensions du tampon de sortie selon le mode Stretch
	uint32_t wsExt = GetWidescreenExtForFrame(_emu, _baseFrameInfo, overscan, stretch);
	_framePack->WsExtPx = wsExt; // lu par le PPU pour les sprites de la bande
	uint32_t outWidth = ((stretch ? cropWidth : _baseFrameInfo.Width) + 2 * wsExt) * scale;
	uint32_t hdHeight = stretch ? (cropHeight * scale) : (_baseFrameInfo.Height * scale);

	// Décalages d'écriture (destination) et de lecture (source)
	uint32_t dstX = (stretch ? 0 : overscan.Left) + wsExt;
	uint32_t dstY = stretch ? 0 : overscan.Top;
	uint32_t srcX = overscan.Left;
	uint32_t srcY = overscan.Top;

	// Décalage pour l'alignement des sprites et additions
	int sprOffsetX = (stretch ? -(int)overscan.Left : 0) + (int)wsExt;
	int sprOffsetY = stretch ? -(int)overscan.Top : 0;

	SnesConsole* console = (SnesConsole*)_emu->GetConsole().get();
	SnesHdPixelData* hdBuffer = console->GetPpu()->GetHdScreenBuffer();
	SnesHdPixelData* hdSubBuffer = console->GetPpu()->GetHdSubScreenOutputBuffer();
	SnesHdPixelData* hdBehindBuffer = console->GetPpu()->GetHdBehindScreenBuffer();
	// Index des queues (sprites + additions) fige par SnesPpu::SendFrame, lu UNE fois ici
	// en meme temps que les buffers HD pour que tout corresponde a la meme frame.
	int hdReadIndex = _framePack->ActiveSpriteQueueReadIndex;

	// ------------------------------------------------------------------
	// COLOR WINDOW : zones dont l'effet SD est supprime (<disableAllColorMathWindow>,
	// <disableColorMathWindow>HASH). Dans ces zones, on utilise la couleur de l'ecran
	// principal AVANT color math (memorisee par le PPU) a la place du pixel SD final.
	// ------------------------------------------------------------------
	const uint16_t* cwPreMath = console->GetPpu()->GetColorWindowPreMathBuffer();
	const auto& cwRegions = _framePack->ColorWindowRegions;
	const auto& cwLabels = _framePack->ColorWindowLabels;
	std::vector<char> cwOff(cwRegions.size(), 0);
	bool anyCwOff = false;
	if(!cwRegions.empty() && cwLabels.size() == 256 * 240 && _baseFrameInfo.Width == 256 && cwPreMath) {
		auto condsOk = [](const std::vector<SnesHdPackCondition*>& conds) {
			for(auto* c : conds) { if(!c->CheckCondition(0, 0, nullptr)) return false; }
			return true;
		};
		bool all = false;
		for(const auto& conds : _framePack->DisableAllColorMathWindowRules) {
			if(condsOk(conds)) { all = true; break; }
		}
		for(size_t i = 0; i < cwRegions.size(); i++) {
			if(all) { cwOff[i] = 1; }
			else {
				for(const auto& rule : _framePack->DisableColorMathWindowRules) {
					if(rule.Hash == cwRegions[i].Hash && condsOk(rule.Conditions)) { cwOff[i] = 1; break; }
				}
			}
			if(cwOff[i]) anyCwOff = true;
		}
	}
	auto cwPixel = [&](uint32_t row, uint32_t col, uint16_t px) -> uint16_t {
		if(!anyCwOff || row >= 240 || col >= 256) return px;
		int16_t l = cwLabels[row * 256 + col];
		return (l >= 0 && l < (int16_t)cwOff.size() && cwOff[l]) ? cwPreMath[row * 256 + col] : px;
	};

	if(_zBuffer.size() != outWidth * hdHeight) {
		_zBuffer.resize(outWidth * hdHeight);
	}
	memset(_zBuffer.data(), 0, _zBuffer.size()); // Remise à zéro du Z-Buffer
	memset(out, 0, outWidth * hdHeight * sizeof(uint32_t)); // Remise à zéro du tampon de couleur HD
	if(wsExt > 0) {
		// Bandes 16:9 : noir opaque (le memset laisse l'alpha a 0)
		uint32_t bandW = wsExt * scale;
		uint32_t rightStart = outWidth - bandW;
		for(uint32_t yy = 0; yy < hdHeight; yy++) {
			uint32_t* rowOut = out + yy * outWidth;
			for(uint32_t xx = 0; xx < bandW; xx++) {
				rowOut[xx] = 0xFF000000;
				rowOut[rightStart + xx] = 0xFF000000;
			}
		}
	}

	// ====================================================================
	// STEP 1: PRE-PASS MODE 7 (OPTIMIZED BSNES-HD PERSPECTIVE & FAST PATH)
	// ====================================================================
	struct SdColorCache
	{
		uint32_t color;
		int diffR;
		int diffG;
		int diffB;
	};


	// ====================================================================
	// <m7model>sprite= / spriteimage= : SPRITES REMPLACES PAR UN MODELE 3D (karts)
	// Entrees de la file des sprites HD dont la tile est reconnue (hash ou PNG) ; entrees OAM dont les rectangles se touchent
	// = un groupe = un modele, pose au point du sol sous le bas du groupe. Le sprite d'origine est retire (hide=on, defaut) :
	// ses pixels deviennent du sol Mode 7 (pixel voisin de la meme ligne, recale) et ses tiles HD ne sont plus dessinees.
	// Seulement sur les lignes Mode 7 (capture de la PPU) : ailleurs (interface, carte du bas...), le sprite reste.
	// ====================================================================
	struct SprGroup { int Rule; int X0, Y0, X1, Y1; double BX0, BY0, BX1, BY1; }; // coordonnees recadrees (pixels SNES) ; X0..Y1 : tiles (inclus), B : pixels opaques des tiles HD (fin exclue)
	// pixels opaques d'une tile HD (alpha >= 128), en pixels SNES dans la tile (0..8) : le bas du dessin, pas le bas de la tile 8x8.
	// Les tailles d'un meme objet (tuyaux, objets poses) n'ont pas toutes leur pied sur la meme ligne de tile : sans cela le pied saute
	// de quelques pixels quand le jeu change de taille, et le modele avance / recule d'un coup.
	static std::unordered_map<const SnesHdPackTileInfo*, std::array<float, 4>> s_tileOpaque; // x0, y0, x1, y1 (fin exclue) ; x0 > x1 = vide
	static const void* s_tileOpaquePack = nullptr;
	if(s_tileOpaquePack != (const void*)_framePack.get()) { s_tileOpaque.clear(); s_tileOpaquePack = (const void*)_framePack.get(); }
	auto tileOpaque = [&](const SnesHdPackTileInfo* t) -> std::array<float, 4> {
		auto it = s_tileOpaque.find(t);
		if(it != s_tileOpaque.end()) return it->second;
		std::array<float, 4> b = { 0.0f, 0.0f, 8.0f, 8.0f };
		const size_t n = t->HdTileData.size();
		if(n == 0) return b; // tile HD pas encore prete : pas de memoire
		const int dim = (int)std::lround(std::sqrt((double)n));
		if(dim > 0 && (size_t)dim * (size_t)dim == n) {
			int x0 = dim, y0 = dim, x1 = -1, y1 = -1;
			for(int yy = 0; yy < dim; yy++) {
				for(int xx = 0; xx < dim; xx++) {
					if((t->HdTileData[(size_t)yy * dim + xx] >> 24) < 128) continue;
					x0 = std::min(x0, xx); x1 = std::max(x1, xx); y0 = std::min(y0, yy); y1 = std::max(y1, yy);
				}
			}
			const float k = 8.0f / (float)dim;
			if(x1 < 0) b = { 1.0f, 1.0f, 0.0f, 0.0f };
			else b = { x0 * k, y0 * k, (x1 + 1) * k, (y1 + 1) * k };
		}
		s_tileOpaque[t] = b;
		return b;
	};
	std::vector<SprGroup> sprGroups;
	uint8_t sprHide[256] = {};
	bool anySprHide = false;
	{
		const auto& mdlS = _framePack->M7Models;
		bool anyS = false;
		for(const auto& m : mdlS) { if(m && m->OnSprite && m->Mesh && m->MatchesCondition()) { anyS = true; break; } }
		const SnesHdM7LineCapture* capS = anyS ? console->GetPpu()->GetMode7LineCapture() : nullptr;
		if(capS) {
			auto m7Row = [&](int cropRow) { const int r = cropRow + (int)srcY; return r >= 0 && r < 240 && capS[r].Valid; };
			for(size_t mi = 0; mi < mdlS.size(); mi++) {
				SnesHdM7ModelInfo* m = mdlS[mi].get();
				if(!m || !m->OnSprite || !m->Mesh || !m->MatchesCondition()) continue;
				int rx0[128], ry0[128], rx1[128], ry1[128];
				double bx0[128], by0[128], bx1[128], by1[128];
				bool has[128] = {}, hasB[128] = {};
				for(const auto& spr : _framePack->ActiveSpritesQueues[hdReadIndex]) {
					if(!spr.HdTile || spr.OamIndex >= 128) continue;
					if(!m->SprPalettes.empty()) {
						// palette de la <tile> HD reconnue (palette du pack ; une tile declaree avec * ne se distingue pas)
						bool palOk = false;
						for(uint32_t pl : m->SprPalettes) { if(spr.HdTile->PaletteHash == pl) { palOk = true; break; } }
						if(!palOk) continue;
					}
					bool hit = false;
					for(uint64_t h : m->SprHashes) { if(h == spr.HdTile->MemoryHash) { hit = true; break; } }
					if(!hit && !m->SprImage.empty() && spr.HdTile->Bitmap) {
						std::string nm = StringUtilities::ToLower(spr.HdTile->Bitmap->PngName);
						for(char& ch : nm) if(ch == '\\') ch = '/';
						hit = nm.size() >= m->SprImage.size() && nm.compare(nm.size() - m->SprImage.size(), m->SprImage.size(), m->SprImage) == 0;
					}
					if(!hit) continue;
					const int x = spr.StartX + sprOffsetX - (int)dstX, y = spr.StartY + sprOffsetY - (int)dstY;
					const int o = spr.OamIndex;
					if(!has[o]) { rx0[o] = x; ry0[o] = y; rx1[o] = x + 7; ry1[o] = y + 7; has[o] = true; }
					else { rx0[o] = std::min(rx0[o], x); ry0[o] = std::min(ry0[o], y); rx1[o] = std::max(rx1[o], x + 7); ry1[o] = std::max(ry1[o], y + 7); }
					std::array<float, 4> ob = tileOpaque(spr.HdTile);
					if(ob[0] < ob[2]) {
						if(spr.HFlip) { const float a = 8.0f - ob[2], c = 8.0f - ob[0]; ob[0] = a; ob[2] = c; }
						if(spr.VFlip) { const float a = 8.0f - ob[3], c = 8.0f - ob[1]; ob[1] = a; ob[3] = c; }
						const double qx0 = x + ob[0], qy0 = y + ob[1], qx1 = x + ob[2], qy1 = y + ob[3];
						if(!hasB[o]) { bx0[o] = qx0; by0[o] = qy0; bx1[o] = qx1; by1[o] = qy1; hasB[o] = true; }
						else { bx0[o] = std::min(bx0[o], qx0); by0[o] = std::min(by0[o], qy0); bx1[o] = std::max(bx1[o], qx1); by1[o] = std::max(by1[o], qy1); }
					}
				}
				// groupes : rectangles OAM qui se touchent (1 pixel d'ecart au plus)
				struct G { int X0, Y0, X1, Y1; std::vector<int> Oam; double B0, B1, B2, B3; bool HasB; };
				std::vector<G> gs;
				for(int o = 0; o < 128; o++) {
					if(has[o]) gs.push_back({ rx0[o], ry0[o], rx1[o], ry1[o], { o }, hasB[o] ? bx0[o] : 0, hasB[o] ? by0[o] : 0, hasB[o] ? bx1[o] : 0, hasB[o] ? by1[o] : 0, hasB[o] });
				}
				for(bool merged = true; merged;) {
					merged = false;
					for(size_t a = 0; a < gs.size() && !merged; a++) {
						for(size_t b = a + 1; b < gs.size(); b++) {
							bool join = false;
							if(m->SprGroupMode == 0) {
								join = gs[a].X0 <= gs[b].X1 + 1 && gs[b].X0 <= gs[a].X1 + 1 && gs[a].Y0 <= gs[b].Y1 + 1 && gs[b].Y0 <= gs[a].Y1 + 1;
							} else if(m->SprGroupMode == 1) {
								// empilees : l'une juste au-dessus de l'autre (0 a 1 pixel d'ecart, pas de recouvrement) et dans la meme colonne
								// (recouvrement horizontal >= 75 % de la plus etroite) : deux objets voisins ou l'un derriere l'autre restent separes
								const int ov = std::min(gs[a].X1, gs[b].X1) - std::max(gs[a].X0, gs[b].X0) + 1;
								const int wmin = std::min(gs[a].X1 - gs[a].X0 + 1, gs[b].X1 - gs[b].X0 + 1);
								const int gab = gs[b].Y0 - gs[a].Y1 - 1, gba = gs[a].Y0 - gs[b].Y1 - 1; // ecart vertical (0 = colles)
								join = ov * 4 >= wmin * 3 && ((gab >= 0 && gab <= 1) || (gba >= 0 && gba <= 1));
							}
							if(join) {
								gs[a].X0 = std::min(gs[a].X0, gs[b].X0); gs[a].Y0 = std::min(gs[a].Y0, gs[b].Y0);
								gs[a].X1 = std::max(gs[a].X1, gs[b].X1); gs[a].Y1 = std::max(gs[a].Y1, gs[b].Y1);
								gs[a].Oam.insert(gs[a].Oam.end(), gs[b].Oam.begin(), gs[b].Oam.end());
								if(gs[b].HasB) {
									if(!gs[a].HasB) { gs[a].B0 = gs[b].B0; gs[a].B1 = gs[b].B1; gs[a].B2 = gs[b].B2; gs[a].B3 = gs[b].B3; gs[a].HasB = true; }
									else { gs[a].B0 = std::min(gs[a].B0, gs[b].B0); gs[a].B1 = std::min(gs[a].B1, gs[b].B1); gs[a].B2 = std::max(gs[a].B2, gs[b].B2); gs[a].B3 = std::max(gs[a].B3, gs[b].B3); }
								}
								gs.erase(gs.begin() + (std::ptrdiff_t)b); merged = true; break;
							}
						}
					}
				}
				for(const G& g : gs) {
					if(!m7Row(g.Y1) && !m7Row(g.Y1 - 1)) continue; // pas pose sur le sol Mode 7
					if(g.HasB) sprGroups.push_back({ (int)mi, g.X0, g.Y0, g.X1, g.Y1, g.B0, g.B1, g.B2, g.B3 });
					else sprGroups.push_back({ (int)mi, g.X0, g.Y0, g.X1, g.Y1, (double)g.X0, (double)g.Y0, (double)g.X1 + 1.0, (double)g.Y1 + 1.0 });
					if(m->HideSprite) { for(int o : g.Oam) sprHide[o] = 1; anySprHide = true; }
				}
			}
		}
		if(anySprHide) {
			// ecran secondaire : un sprite qui y figure (color math) serait encore dessine par-dessus -> vide
			if(hdSubBuffer) {
				for(uint32_t y = 0; y < cropHeight; y++) {
					const size_t rowOff = (size_t)(y + srcY) * _baseFrameInfo.Width + srcX;
					for(uint32_t x = 0; x < cropWidth; x++) {
						SnesHdPixelData& p = hdSubBuffer[rowOff + x];
						if(p.IsSprite && p.OamIndex < 128 && sprHide[p.OamIndex]) p = SnesHdPixelData();
					}
				}
			}
			// pixels des sprites retires -> sol : pixel Mode 7 voisin de la meme ligne (coordonnees de carte recalees), couleur SD inchangee
			for(uint32_t y = 0; y < cropHeight; y++) {
				const size_t rowOff = (size_t)(y + srcY) * _baseFrameInfo.Width + srcX;
				for(uint32_t x = 0; x < cropWidth; x++) {
					SnesHdPixelData& p = hdBuffer[rowOff + x];
					if(!p.IsSprite || p.OamIndex >= 128 || !sprHide[p.OamIndex]) continue;
					int nbx = -1;
					for(int d = 1; d < (int)cropWidth && nbx < 0; d++) {
						const int xl = (int)x - d, xr = (int)x + d;
						if(xl >= 0) { const SnesHdPixelData& q = hdBuffer[rowOff + xl]; if(!q.IsSprite && q.IsMode7) nbx = xl; }
						if(nbx < 0 && xr < (int)cropWidth) { const SnesHdPixelData& q = hdBuffer[rowOff + xr]; if(!q.IsSprite && q.IsMode7) nbx = xr; }
					}
					const uint16_t sd = ppuOutputBuffer[rowOff + x];
					if(nbx >= 0) {
						const SnesHdPixelData& q = hdBuffer[rowOff + nbx];
						SnesHdPixelData np = q;
						np.M7XValue = q.M7XValue + q.M7A * ((int)x - nbx);
						np.M7YValue = q.M7YValue + q.M7C * ((int)x - nbx);
						np.BaseColor = sd; // pas de teinte par le color math (couleur SD du sprite = couleur de base)
						p = np;
					} else {
						p = SnesHdPixelData();
						p.BaseColor = sd;
					}
				}
			}
		}
	}

	// ====================================================================
	// MODE 7 HD - TILES INDIVIDUELLES (<m7tiles>) VISIBLES CETTE FRAME
	// Carte Mode 7 = grille de 128 x 128 cases de 8x8 texels. On releve, a partir des pixels
	// SNES ou la console affiche une tile HD (buffers main et sub), quelle tile occupe quelle
	// case. Le rendu HD de la piste echantillonne ensuite ces tiles a la resolution HD
	// (contours nets, perspective lissee, mipmaps) au lieu de les dessiner bloc par bloc.
	// ====================================================================
	std::vector<SnesHdMode7Image*> m7CellTile;
	std::vector<uint32_t> m7CellHash; // hash de la tile de chaque case (pour <m7relief>)
	SnesHdMode7Image* m7OutsideTile = nullptr; // tile affichee hors de la carte (Mode 7 "fill with tile 0")
	bool anyM7Cell = false;
	{
		std::unordered_map<uint32_t, SnesHdMode7Image*> imgByHash;
		auto scanTiles = [&](const SnesHdPixelData* buf) {
			if(!buf) return;
			for(uint32_t yy = 0; yy < cropHeight; yy++) {
				const SnesHdPixelData* row = buf + (yy + srcY) * _baseFrameInfo.Width + srcX;
				for(uint32_t xx = 0; xx < cropWidth; xx++) {
					const SnesHdPixelData& p = row[xx];
					if(!p.IsMode7Tile) continue;
					SnesHdMode7Image* img;
					auto it = imgByHash.find(p.M7TileHash);
					if(it != imgByHash.end()) {
						img = it->second;
					} else {
						img = _framePack->GetMode7Image(p.M7TileHash);
						BuildMode7TileMips(img);
						imgByHash[p.M7TileHash] = img;
					}
					if(!img || img->TileMips.empty()) continue;
					int32_t mx = p.M7XValue >> 8, my = p.M7YValue >> 8;
					if(!p.M7LargeMap) { mx &= 1023; my &= 1023; } // carte repetee : la case est repliee
					if(m7CellTile.empty()) { m7CellTile.assign(128 * 128, nullptr); m7CellHash.assign(128 * 128, 0); }
					if(mx < 0 || my < 0 || mx > 1023 || my > 1023) {
						m7OutsideTile = img;
					} else {
						m7CellTile[(size_t)(my >> 3) * 128 + (mx >> 3)] = img;
						m7CellHash[(size_t)(my >> 3) * 128 + (mx >> 3)] = p.M7TileHash;
					}
					anyM7Cell = true;
				}
			}
		};
		scanTiles(hdBuffer);
		scanTiles(hdSubBuffer);
		// carte complete de la PPU (toutes les cases, meme hors des pixels de l'ecran) : les cases au loin qu'aucun pixel SNES ne
		// montre (une piece fait moins d'un pixel) etaient inconnues une image sur deux -> <m7relief>, <m7model>tile=, <m7light>tile=
		// clignotaient. Les cases relevees a l'ecran gardent leur valeur ; les autres viennent de la VRAM.
		{
			// toutes les cases : aussi celles dont la tile n'a pas d'image HD (<m7model>tile=, <m7light>tile=, <m7relief> sans <m7tiles>)
			const uint32_t* cells = console->GetPpu()->GetMode7CellHashes();
			if(cells) {
				for(size_t c = 0; c < 128 * 128; c++) {
					if(!cells[c] || (!m7CellHash.empty() && m7CellHash[c])) continue;
					auto it = imgByHash.find(cells[c]);
					SnesHdMode7Image* img;
					if(it != imgByHash.end()) img = it->second;
					else { img = _framePack->Mode7Maps.empty() ? nullptr : _framePack->GetMode7Image(cells[c]); if(img) BuildMode7TileMips(img); imgByHash[cells[c]] = img; }
					if(m7CellTile.empty()) { m7CellTile.assign(128 * 128, nullptr); m7CellHash.assign(128 * 128, 0); }
					m7CellHash[c] = cells[c];
					if(!img || img->TileMips.empty()) continue;
					m7CellTile[c] = img;
					anyM7Cell = true;
				}
			}
		}
	}

	// ====================================================================
	// MODE 7 HD - PHASE 1 (sequentielle) : preparation de chaque ligne
	// (ligne de reference, image HD selon les conditions, mipmaps, derivee verticale)
	// ====================================================================
	struct M7Line
	{
		SnesHdMode7Image* Img = nullptr;
		SnesHdPixelData Ref;
		SnesHdPixelData Next;
		uint32_t RefX = 0;
		uint32_t NextRefX = 0;
		bool HasNext = false;
		float Dy[4] = { 0, 0, 0, 0 }; // ecart ligne SNES suivante : d0x, d0y, gradX, gradY (8.8, texels SNES)
		bool UseFit = false;           // parametres lisses actifs sur cette ligne
		bool FitFirst = false, FitLast = false; // premiere / derniere ligne de sa zone
		double Inv = 0;                // 1/echelle lissee
		double DirX = 1, DirY = 0;     // direction lissee du pas
		double U[2] = { 0 }, V[2] = { 0 }, W[2] = { 0 }; // origine locale : P = U + V*s + W*(l - ligne)
	};
	std::vector<M7Line> m7Lines(cropHeight);
	bool anyMode7 = false;
	// <m7world> floor=off sans <m7img> : les lignes Mode 7 prennent une image vide (jamais lue) pour passer quand meme par le rendu HD
	// (lissage, perspective par pixel HD) des <m7tiles> seules ; rendues a nul hors des lignes floor=off apres le calcul des vues
	static SnesHdPackBitmapInfo s_m7TilesOnlyBmp;
	static SnesHdMode7Image s_m7TilesOnlyImg;
	s_m7TilesOnlyImg.Bitmap = &s_m7TilesOnlyBmp;
	s_m7TilesOnlyImg.Scale = 4;
	s_m7TilesOnlyImg.FilterMode = Mode7FilterMode::Bilinear;
	bool m7TilesOnlyWanted = false;
	for(const auto& mdp : _framePack->M7Models) {
		if(mdp && mdp->World && mdp->FloorOff && !mdp->TilesOff && mdp->Mesh && mdp->MatchesCondition()) { m7TilesOnlyWanted = true; break; }
	}
	const SnesHdM7LineCapture* m7CapFb = m7TilesOnlyWanted ? console->GetPpu()->GetMode7LineCapture() : nullptr;
	{
		bool haveLastDy = false;
		float lastDy[4] = { 0, 0, 0, 0 };
		for(uint32_t y = 0; y < cropHeight; y++) {
			uint32_t snesY = y + srcY;
			M7Line& L = m7Lines[y];

			bool found = false;
			for(uint32_t tx = 0; tx < cropWidth; tx++) {
				uint32_t offset = snesY * _baseFrameInfo.Width + tx + srcX;
				if(hdBuffer[offset].IsMode7) { L.Ref = hdBuffer[offset]; L.RefX = tx; found = true; break; }
			}
			if(!found && m7TilesOnlyWanted && m7CapFb && snesY < 240 && m7CapFb[snesY].Valid) {
				// floor=off sans <m7img> : la PPU ne marque aucun pixel IsMode7 -> parametres de la ligne lus dans sa capture Mode 7
				const SnesHdM7LineCapture& c0 = m7CapFb[snesY];
				L.Ref = SnesHdPixelData();
				L.Ref.IsMode7 = true; L.Ref.M7LargeMap = c0.LargeMap != 0;
				L.Ref.M7A = c0.A; L.Ref.M7C = c0.C;
				L.Ref.M7XValue = c0.StartX + c0.A * (int32_t)srcX; L.Ref.M7YValue = c0.StartY + c0.C * (int32_t)srcX;
				L.RefX = 0; found = true;
				L.Next = L.Ref; L.NextRefX = 0; L.HasNext = false;
				if(snesY + 1 < 240 && m7CapFb[snesY + 1].Valid) {
					const SnesHdM7LineCapture& c1 = m7CapFb[snesY + 1];
					L.Next.M7A = c1.A; L.Next.M7C = c1.C; L.Next.M7LargeMap = c1.LargeMap != 0;
					L.Next.M7XValue = c1.StartX + c1.A * (int32_t)srcX; L.Next.M7YValue = c1.StartY + c1.C * (int32_t)srcX;
					L.HasNext = true;
				}
				L.Img = &s_m7TilesOnlyImg;
				anyMode7 = true;
				const float d0x = (float)(L.Next.M7XValue - L.Ref.M7XValue), d0y = (float)(L.Next.M7YValue - L.Ref.M7YValue);
				const float lenSd = std::sqrt(d0x * d0x + d0y * d0y) / 256.0f;
				if(L.HasNext && lenSd <= 256.0f) {
					L.Dy[0] = d0x; L.Dy[1] = d0y; L.Dy[2] = (float)(L.Next.M7A - L.Ref.M7A); L.Dy[3] = (float)(L.Next.M7C - L.Ref.M7C);
					lastDy[0] = L.Dy[0]; lastDy[1] = L.Dy[1]; lastDy[2] = L.Dy[2]; lastDy[3] = L.Dy[3]; haveLastDy = true;
				} else if(haveLastDy) {
					for(int k = 0; k < 4; k++) L.Dy[k] = lastDy[k];
				}
				continue;
			}
			if(!found) continue;

			if(snesY + 1 < _baseFrameInfo.Height) {
				for(uint32_t tx = 0; tx < cropWidth; tx++) {
					uint32_t offset = (snesY + 1) * _baseFrameInfo.Width + tx + srcX;
					if(hdBuffer[offset].IsMode7) { L.Next = hdBuffer[offset]; L.NextRefX = tx; L.HasNext = true; break; }
				}
			}
			if(!L.HasNext) { L.Next = L.Ref; L.NextRefX = L.RefX; }

			SnesHdMode7Image* img = _framePack->GetMode7Image(L.Ref.M7MapHash);
			if(!img || !img->Bitmap || img->Bitmap->PixelData.empty()) {
				if(!m7TilesOnlyWanted) continue;
				img = &s_m7TilesOnlyImg; // floor=off sans <m7img>
			} else {
				BuildMode7MipChain(img->Bitmap, 1024 * img->Scale);
			}
			L.Img = img;
			anyMode7 = true;

			int32_t sX = L.Ref.M7XValue - (L.Ref.M7A * (int32_t)L.RefX);
			int32_t sY = L.Ref.M7YValue - (L.Ref.M7C * (int32_t)L.RefX);
			int32_t nX = L.Next.M7XValue - (L.Next.M7A * (int32_t)L.NextRefX);
			int32_t nY = L.Next.M7YValue - (L.Next.M7C * (int32_t)L.NextRefX);
			float d0x = (float)(nX - sX), d0y = (float)(nY - sY);
			float gx = (float)(L.Next.M7A - L.Ref.M7A), gy = (float)(L.Next.M7C - L.Ref.M7C);
			float lenSd = std::sqrt(d0x * d0x + d0y * d0y) / 256.0f;
			bool discontinuity = !L.HasNext || L.Next.M7MapHash != L.Ref.M7MapHash || lenSd > 256.0f;
			if(discontinuity) {
				if(haveLastDy) { d0x = lastDy[0]; d0y = lastDy[1]; gx = lastDy[2]; gy = lastDy[3]; }
			} else {
				lastDy[0] = d0x; lastDy[1] = d0y; lastDy[2] = gx; lastDy[3] = gy; haveLastDy = true;
			}
			L.Dy[0] = d0x; L.Dy[1] = d0y; L.Dy[2] = gx; L.Dy[3] = gy;
		}

		// ------------------------------------------------------------------
		// LISSAGE DES PARAMETRES MODE 7 (anti-ondulation des droites)
		// Le jeu calcule A/C et l'origine de chaque ligne avec des arrondis : d'une ligne a
		// l'autre ces petites erreurs font onduler les droites en HD. Pour chaque ligne, on
		// ajuste localement (fenetre de 9 lignes) :
		//   - 1/echelle : polynome de degre 2 (Savitzky-Golay)  -> suit la perspective du jeu
		//   - direction du pas : moyenne des directions
		//   - origine : P = U + V*s + W*(l - lc)                 -> relation d'un plan en perspective
		// Aucune hypothese globale sur la camera (Mario Kart deforme volontairement sa perspective).
		// Zone conservee en valeurs brutes si une ligne s'ecarte trop des valeurs du jeu.
		// ------------------------------------------------------------------
		auto solve3 = [](double M[3][3], const double B[3], double X[3]) -> bool {
			double a[3][4];
			for(int r = 0; r < 3; r++) { for(int c = 0; c < 3; c++) a[r][c] = M[r][c]; a[r][3] = B[r]; }
			for(int c = 0; c < 3; c++) {
				int piv = c;
				for(int r = c + 1; r < 3; r++) if(std::abs(a[r][c]) > std::abs(a[piv][c])) piv = r;
				if(std::abs(a[piv][c]) < 1e-12) return false;
				if(piv != c) for(int k = 0; k < 4; k++) std::swap(a[c][k], a[piv][k]);
				for(int r = 0; r < 3; r++) {
					if(r == c) continue;
					double fct = a[r][c] / a[c][c];
					for(int k = c; k < 4; k++) a[r][k] -= fct * a[c][k];
				}
			}
			for(int r = 0; r < 3; r++) X[r] = a[r][3] / a[r][r];
			return true;
		};

		std::string fitReport;   // ex: "[lignes 35-113 : CORRIGEE (...)]"
		std::string fitPattern;  // idem sans les valeurs (journal uniquement aux changements)
		uint32_t y0 = 0;
		while(y0 < cropHeight) {
			if(!m7Lines[y0].Img) { y0++; continue; }
			uint32_t y1 = y0 + 1;
			while(y1 < cropHeight && m7Lines[y1].Img == m7Lines[y0].Img &&
					m7Lines[y1].Ref.M7MapHash == m7Lines[y0].Ref.M7MapHash && m7Lines[y1 - 1].HasNext) {
				y1++;
			}
			const int n = (int)(y1 - y0);
			std::string verdict = "trop courte";
			double maxErrP = 0, maxErrS = 0;
			if(n >= 5) {
				verdict = "rejetee";
				std::vector<double> l(n), sx(n), sy(n), px(n), py(n), inv(n), invS(n), s(n), dX(n), dY(n), U0(n), U1(n), V0(n), V1(n), W0(n), W1(n);
				std::vector<char> linePass(n, 0);
				bool ok = true;
				for(int i = 0; i < n && ok; i++) {
					const M7Line& L = m7Lines[y0 + i];
					l[i] = (double)(y0 + i);
					sx[i] = (double)L.Ref.M7A;
					sy[i] = (double)L.Ref.M7C;
					px[i] = (double)L.Ref.M7XValue - (double)L.Ref.M7A * (double)L.RefX;
					py[i] = (double)L.Ref.M7YValue - (double)L.Ref.M7C * (double)L.RefX;
					double mag = std::sqrt(sx[i] * sx[i] + sy[i] * sy[i]);
					if(mag < 1.0) { ok = false; break; }
					inv[i] = 1.0 / mag;
				}
				const int halfW = 4;
				for(int i = 0; i < n && ok; i++) {
					int a = std::max(0, i - halfW), b = std::min(n - 1, i + halfW);
					// 1/echelle : regression quadratique centree sur la ligne i
					double m[3][3] = { { 0 } }, rhs[3] = { 0 }, c[3];
					double ux = 0, uy = 0;
					for(int j = a; j <= b; j++) {
						double d = l[j] - l[i];
						double f[3] = { 1.0, d, d * d };
						for(int r = 0; r < 3; r++) { for(int q = 0; q < 3; q++) m[r][q] += f[r] * f[q]; rhs[r] += f[r] * inv[j]; }
						double mg = 1.0 / inv[j];
						ux += sx[j] / mg; uy += sy[j] / mg;
					}
					invS[i] = ((b - a) >= 2 && solve3(m, rhs, c) && c[0] > 0) ? c[0] : inv[i];
					double un = std::sqrt(ux * ux + uy * uy);
					if(un < 1e-9) { ok = false; break; }
					dX[i] = ux / un; dY[i] = uy / un;
					s[i] = 1.0 / invS[i];
				}
				for(int i = 0; i < n && ok; i++) {
					int a = std::max(0, i - halfW), b = std::min(n - 1, i + halfW);
					// Origine : P = a0 + a1*(s - s_i) + a2*(l - l_i)
					double m[3][3] = { { 0 } }, bxv[3] = { 0 }, byv[3] = { 0 }, cx[3], cy[3];
					for(int j = a; j <= b; j++) {
						double f[3] = { 1.0, s[j] - s[i], l[j] - l[i] };
						for(int r = 0; r < 3; r++) { for(int q = 0; q < 3; q++) m[r][q] += f[r] * f[q]; bxv[r] += f[r] * px[j]; byv[r] += f[r] * py[j]; }
					}
					if(solve3(m, bxv, cx) && solve3(m, byv, cy)) {
						U0[i] = cx[0] - cx[1] * s[i]; V0[i] = cx[1]; W0[i] = cx[2];
						U1[i] = cy[0] - cy[1] * s[i]; V1[i] = cy[1]; W1[i] = cy[2];
					} else {
						// Echelle constante sur la fenetre (carte plane) : P = a0 + a2*(l - l_i)
						double sw = 0, sl = 0, sll = 0, spx = 0, spy = 0, slpx = 0, slpy = 0;
						for(int j = a; j <= b; j++) {
							double d = l[j] - l[i];
							sw += 1; sl += d; sll += d * d; spx += px[j]; spy += py[j]; slpx += d * px[j]; slpy += d * py[j];
						}
						double den = sw * sll - sl * sl;
						if(std::abs(den) < 1e-9) { ok = false; break; }
						W0[i] = (sw * slpx - sl * spx) / den; U0[i] = (spx - W0[i] * sl) / sw; V0[i] = 0;
						W1[i] = (sw * slpy - sl * spy) / den; U1[i] = (spy - W1[i] * sl) / sw; V1[i] = 0;
					}
					// Verification par rapport aux valeurs du jeu
					double fx = U0[i] + V0[i] * s[i], fy = U1[i] + V1[i] * s[i];
					double errP = std::sqrt((fx - px[i]) * (fx - px[i]) + (fy - py[i]) * (fy - py[i])) / 256.0;
					double fsx = dX[i] * s[i], fsy = dY[i] * s[i];
					double magS = 1.0 / inv[i];
					double errS = std::sqrt((fsx - sx[i]) * (fsx - sx[i]) + (fsy - sy[i]) * (fsy - sy[i])) / magS;
					// Ecart de position exprime en PIXELS d'ecran (pres de l'horizon, 1 pixel = beaucoup de texels)
					double errPix = errP / std::max(magS / 256.0, 1e-6);
					linePass[i] = (errPix <= 1.0 && errS <= 0.04) ? 1 : 0;
					maxErrP = std::max(maxErrP, errPix); maxErrS = std::max(maxErrS, errS);
				}
				if(ok) {
					int passed = 0;
					for(int i = 0; i < n; i++) passed += linePass[i];
					verdict = (passed == n) ? std::string("CORRIGEE") :
						("CORRIGEE " + std::to_string(passed) + "/" + std::to_string(n) + " lignes");
					if(passed == 0) verdict = "rejetee";
					for(int i = 0; i < n; i++) {
						M7Line& L = m7Lines[y0 + i];
						if(!linePass[i]) continue; // cette ligne garde les valeurs brutes du jeu
						L.UseFit = true;
						L.Inv = invS[i]; L.DirX = dX[i]; L.DirY = dY[i];
						L.U[0] = U0[i]; L.V[0] = V0[i]; L.W[0] = W0[i];
						L.U[1] = U1[i]; L.V[1] = V1[i]; L.W[1] = W1[i];
						L.FitFirst = (i == 0);
						L.FitLast = (i == n - 1);
					}
				}
			}
			fitPattern += "[" + std::to_string(y0) + "-" + std::to_string(y1 - 1) + " " + verdict.substr(0, 8) + "] ";
			char buf[96];
			snprintf(buf, sizeof(buf), " (ecart max %.2f pixel, %.1f%%)", maxErrP, maxErrS * 100.0);
			fitReport += "[lignes " + std::to_string(y0) + "-" + std::to_string(y1 - 1) + " : " + verdict + (n >= 5 ? std::string(buf) : std::string()) + "] ";
			y0 = y1;
		}
		// (Journal du lissage retire : decommenter pour diagnostiquer)
		// MessageManager::Log("[HD-MODE7] Lissage perspective : " + fitReport);
		(void)fitPattern; (void)fitReport;
	}

	// ====================================================================
	// SOCLE 3D EN AVANCE : camera Mode 7 + envoi des modeles a la carte graphique des la fin de la phase 1,
	// pour que la carte graphique travaille pendant que le processeur dessine la piste et les sprites.
	// ====================================================================
	// CAMERA MODE 7 RECONSTRUITE (socle 3D) + <3DParticles>
	// Voir SnesHdMode7Camera.h et docs/claude/10_Mode7_Camera_3D.md
	// ====================================================================
	auto& hdParts3D = _framePack->Particles3D;
	bool m7DebugOn = _framePack->M7CameraDebug;
	for(auto* c : _framePack->M7CameraDebugConditions) {
		if(!c->CheckCondition(0, 0, nullptr)) { m7DebugOn = false; break; }
	}
	std::vector<SnesHdM7Zone> m7Zones; // toutes les zones Mode 7 de l'ecran
	std::vector<uint8_t> m7FloorOff;   // <m7world> floor=off : par ligne recadree, 1 = grosse texture non dessinee (<m7tiles> gardees), 2 = rien
	uint32_t m7FloorColor = 0;
	static std::vector<uint8_t> s_m7TileMask; // <m7tiles> dessinees sur une ligne floor=off : posees au sol, devant le sol du modele
	static std::vector<uint32_t> s_m7TileCol; // <m7tiles> d'une ligne floor=off rendues en HD (perspective par pixel HD, bords lisses), posees apres le monde 3D
	std::vector<uint8_t> m7TileLine;          // ligne floor=off dont les <m7tiles> sont dans s_m7TileCol
	bool m7TileMarks = false;
	std::vector<int> m7Views;          // zones en perspective avec camera valide (vue 0 = haut, 1 = bas)
	// la camera sert a TOUS les effets 3D (relief, panneaux, modeles, lumieres, effets, liquide, lumieres de sprites)
	const SnesHdPackData& pk3 = *_framePack;
	const bool m7CamNeeded = m7DebugOn || !hdParts3D.empty() || !pk3.M7Reliefs.empty() || !pk3.M7Billboards.empty() || !pk3.M7Models.empty() ||
		!pk3.M7Lights.empty() || !pk3.M7Ambients.empty() || !pk3.M7Liquids.empty() || !pk3.M7Effects.empty() || !pk3.SpriteLights.empty();
	if(m7CamNeeded) {
		const SnesHdM7LineCapture* cap = console->GetPpu()->GetMode7LineCapture();
		std::vector<SnesHdM7CamLine> camLines(cropHeight);
		for(uint32_t y = 0; y < cropHeight && cap; y++) {
			uint32_t row = y + srcY;
			if(row >= 240 || !cap[row].Valid) continue;
			SnesHdM7CamLine& cl = camLines[y];
			cl.Valid = true;
			cl.LargeMap = cap[row].LargeMap != 0;
			const M7Line& L = m7Lines[y];
			if(L.UseFit && L.Inv > 1e-12) {
				// memes parametres lisses que le rendu Mode 7 HD (origine a x = 0 de l'image recadree)
				double scl = 1.0 / L.Inv;
				cl.Sx = L.DirX * scl / 256.0; cl.Sy = L.DirY * scl / 256.0;
				cl.Px = (L.U[0] + L.V[0] * scl) / 256.0; cl.Py = (L.U[1] + L.V[1] * scl) / 256.0;
				cl.Smoothed = true;
			} else {
				cl.Sx = cap[row].A / 256.0; cl.Sy = cap[row].C / 256.0;
				cl.Px = cap[row].StartX / 256.0 + cl.Sx * (double)srcX;
				cl.Py = cap[row].StartY / 256.0 + cl.Sy * (double)srcX;
			}
		}
		SnesHdBuildMode7Zones(camLines, (double)cropWidth * 0.5, m7Zones);
		for(size_t z = 0; z < m7Zones.size() && m7Views.size() < 2; z++) {
			if(m7Zones[z].Perspective && m7Zones[z].HasPinhole) m7Views.push_back((int)z);
		}
		// <m7world> floor=off : lignes de sol des vues ou le monde 3D remplace la texture Mode 7 (rien n'est dessine pour le sol)
		for(size_t vw = 0; vw < m7Views.size(); vw++) {
			const SnesHdM7Zone& zf = m7Zones[m7Views[vw]];
			const uint32_t viewMapF = m7Lines[zf.Y1].Img ? m7Lines[zf.Y1].Ref.M7MapHash : 0;
			for(const auto& mdp : _framePack->M7Models) {
				if(!mdp || !mdp->World || !mdp->FloorOff || !mdp->Mesh) continue;
				if(!SnesHdMapMatch(mdp->AnyMap, mdp->MapHashes, mdp->MapHash, viewMapF) || !mdp->MatchesCondition()) continue;
				if(m7FloorOff.empty()) m7FloorOff.assign(cropHeight, 0);
				const uint8_t mode = mdp->TilesOff ? 2 : 1;
				for(int y = std::max(0, zf.Y0); y <= zf.Y1 && y < (int)cropHeight; y++) { m7FloorOff[(size_t)y] = mode; m7FloorColor = mdp->FloorColor; }
				if(mode == 1) m7TileMarks = true;
				break;
			}
		}
		if(m7TileMarks) s_m7TileMask.assign((size_t)outWidth * hdHeight, 0);
		if(m7TileMarks && s_m7TileCol.size() != (size_t)outWidth * hdHeight) s_m7TileCol.assign((size_t)outWidth * hdHeight, 0u);
		// <m7world> stabilize=on : camera de toute la zone (HasPinW) moyennee avec celle de l'image precedente (valeurs brutes) :
		// le jeu alterne deux vues Mode 7 legerement differentes d'une image a l'autre -> va-et-vient du monde 3D. La moyenne de deux
		// images consecutives l'annule (retard d'une demi-image, constant). Remise a zero si la camera saute (changement d'ecran).
		// stabilize=auto (defaut) : moyenne seulement si l'alternance est mesuree : la variation de la camera change de sens a
		// chaque image (difference seconde de la position qui s'inverse), sur une moyenne glissante d'environ 10 images.
		// <m7world> : caracteristiques de la camera (horizon, hauteur, focale, axe) LISSEES d'une image a l'autre. Ajustees sur toute
		// la zone, elles tremblent un peu a chaque image (valeurs du jeu peu precises pres de l'horizon : zone haute du patch plein
		// ecran de Super Mario Kart) -> monde 3D et skybox qui tremblent vers l'horizon. Elles ne changent presque jamais pendant une
		// course : moyenne glissante (~12 images), remise a zero si elles sautent (changement de vue, zoom). La position de la camera
		// est ensuite recalculee avec ces valeurs, en donnant plus de poids aux lignes proches (les plus precises).
		{
			struct Intr { bool Ok = false; uint32_t Frame = 0; double H = 0, Ht = 0, F = 0, Ax = 0; };
			static Intr s_intr[2];
			const uint32_t frameI = _framePack->ScreenInfo.FrameNumber;
			const double centerXI = (double)cropWidth * 0.5;
			for(size_t vw = 0; vw < m7Views.size() && vw < 2; vw++) {
				SnesHdM7Zone& zn = m7Zones[m7Views[vw]];
				Intr& st = s_intr[vw];
				if(!zn.HasPinW) { st.Ok = false; continue; }
				// diagnostic (<m7world> debug=on) : variation moyenne d'une image a l'autre des valeurs BRUTES de la camera, et
				// nombre d'images ou le lissage des lignes Mode 7 (UseFit) change sur la zone -> ce qui tremble
				{
					struct Dg { bool Ok = false; double H, F, Ht, Ax, Yaw, Cx, Cy; int Fit; double sH = 0, sF = 0, sHt = 0, sAx = 0, sYaw = 0, sC = 0; int n = 0, fitFlips = 0, fitMin = 1 << 30, fitMax = -1; };
					static Dg s_dg[2];
					bool dbg = false;
					for(const auto& mdp : _framePack->M7Models) { if(mdp && mdp->World && mdp->Debug) { dbg = true; break; } }
					if(dbg) {
						Dg& d = s_dg[vw];
						int fit = 0;
						for(int y = std::max(0, zn.Y0); y <= zn.Y1 && y < (int)cropHeight; y++) { if(m7Lines[(size_t)y].UseFit) fit++; }
						const double yaw = std::atan2(zn.FyW, zn.FxW) * 57.29577951308232;
						if(d.Ok) {
							double dy = yaw - d.Yaw; while(dy > 180) dy -= 360; while(dy < -180) dy += 360;
							d.sH += std::abs(zn.HorizonW - d.H); d.sF += std::abs(zn.FocalW - d.F); d.sHt += std::abs(zn.HeightW - d.Ht);
							d.sAx += std::abs(zn.AxisXW - d.Ax); d.sYaw += std::abs(dy);
							d.sC += std::sqrt((zn.CxW - d.Cx) * (zn.CxW - d.Cx) + (zn.CyW - d.Cy) * (zn.CyW - d.Cy));
							if(fit != d.Fit) d.fitFlips++;
							d.n++;
						}
						d.fitMin = std::min(d.fitMin, fit); d.fitMax = std::max(d.fitMax, fit);
						d.Ok = true; d.H = zn.HorizonW; d.F = zn.FocalW; d.Ht = zn.HeightW; d.Ax = zn.AxisXW; d.Yaw = yaw; d.Cx = zn.CxW; d.Cy = zn.CyW; d.Fit = fit;
						if(d.n >= 120) {
							char b[400];
							snprintf(b, sizeof(b), "[HD-M7WORLD] vue %d, lignes %d-%d : variation moyenne par image (brut) horizon %.3f px, focale %.3f, hauteur %.3f, axe %.3f px, cap %.4f deg, position %.3f texels ; horizon %.1f focale %.1f hauteur %.1f ; lignes lissees %d..%d/%d, change %d fois / %d images",
								(int)vw + 1, zn.Y0, zn.Y1, d.sH / d.n, d.sF / d.n, d.sHt / d.n, d.sAx / d.n, d.sYaw / d.n, d.sC / d.n, zn.HorizonW, zn.FocalW, zn.HeightW,
								d.fitMin, d.fitMax, zn.Count(), d.fitFlips, d.n);
							MessageManager::Log(b);
							d.sH = d.sF = d.sHt = d.sAx = d.sYaw = d.sC = 0; d.n = 0; d.fitFlips = 0; d.fitMin = 1 << 30; d.fitMax = -1;
						}
					}
				}
				const bool keep = st.Ok && frameI - st.Frame <= 2 &&
					std::abs(zn.FocalW - st.F) < 0.15 * st.F && std::abs(zn.HeightW - st.Ht) < 0.15 * st.Ht &&
					std::abs(zn.HorizonW - st.H) < 8.0 && std::abs(zn.AxisXW - st.Ax) < 8.0;
				if(keep) {
					const double k = 0.08;
					st.H += (zn.HorizonW - st.H) * k; st.Ht += (zn.HeightW - st.Ht) * k;
					st.F += (zn.FocalW - st.F) * k; st.Ax += (zn.AxisXW - st.Ax) * k;
				} else {
					st.H = zn.HorizonW; st.Ht = zn.HeightW; st.F = zn.FocalW; st.Ax = zn.AxisXW;
				}
				st.Ok = true; st.Frame = frameI;
				// position : f = fa + focale x m, r = ra + rb x m (m = texels par pixel), fa / ra = moyennes ponderees par Inv^2
				const int nI = zn.Count();
				const double rb = centerXI - st.Ax;
				double sw = 0, sf = 0, sr = 0;
				for(int i = 0; i < nI; i++) {
					const double inv = zn.Inv[(size_t)i];
					if(inv <= 1e-9) continue;
					const double cx = zn.Px[(size_t)i] + zn.Sx[(size_t)i] * centerXI, cy = zn.Py[(size_t)i] + zn.Sy[(size_t)i] * centerXI;
					const double m = 1.0 / inv, w = inv * inv;
					sf += w * ((cx * zn.FxW + cy * zn.FyW) - st.F * m);
					sr += w * ((cx * zn.RxW + cy * zn.RyW) - rb * m);
					sw += w;
				}
				zn.HorizonW = st.H; zn.HeightW = st.Ht; zn.FocalW = st.F; zn.AxisXW = st.Ax;
				if(sw > 0) {
					const double fa = sf / sw, ra = sr / sw;
					zn.CxW = fa * zn.FxW + ra * zn.RxW; zn.CyW = fa * zn.FyW + ra * zn.RyW;
				}
			}
		}
		int stabMode = 0; // 0 off, 1 on, 2 auto (le plus fort des <m7world>)
		for(const auto& mdp : _framePack->M7Models) { if(mdp && mdp->World) stabMode = std::max(stabMode, mdp->Stabilize == 1 ? 3 : mdp->Stabilize); }
		struct PinW { bool Ok = false; uint32_t Frame = 0; double H, F, Ht, Ax, Cx, Cy, Fx, Fy, Rx, Ry; };
		struct PinHist { PinW Prev; double P2x = 0, P2y = 0, Ex = 0, Ey = 0; int N = 0; float Score = 0.0f; bool Alt = false; };
		static PinHist s_pin[2];
		const uint32_t frameNo = _framePack->ScreenInfo.FrameNumber;
		for(size_t vw = 0; vw < m7Views.size() && vw < 2; vw++) {
			SnesHdM7Zone& zn = m7Zones[m7Views[vw]];
			PinHist& hs = s_pin[vw];
			PinW& pv = hs.Prev;
			if(!zn.HasPinW) { pv.Ok = false; hs.N = 0; continue; }
			const PinW cur = { true, frameNo, zn.HorizonW, zn.FocalW, zn.HeightW, zn.AxisXW, zn.CxW, zn.CyW, zn.FxW, zn.FyW, zn.RxW, zn.RyW };
			const bool cont = pv.Ok && frameNo - pv.Frame <= 2 && std::abs(cur.Cx - pv.Cx) < 64.0 && std::abs(cur.Cy - pv.Cy) < 64.0 && (cur.Fx * pv.Fx + cur.Fy * pv.Fy) > 0.9;
			if(!cont) hs.N = 0;
			// detection de l'alternance (valeurs brutes) : e = (c - p1) - (p1 - p2) ; alternance si e change de sens d'une image a l'autre
			if(cont && hs.N >= 2) {
				const double ex = (cur.Cx - pv.Cx) - (pv.Cx - hs.P2x), ey = (cur.Cy - pv.Cy) - (pv.Cy - hs.P2y);
				const double le = std::sqrt(ex * ex + ey * ey), lp = std::sqrt(hs.Ex * hs.Ex + hs.Ey * hs.Ey);
				const bool alt = le > 0.05 && lp > 0.05 && (ex * hs.Ex + ey * hs.Ey) < -0.5 * le * lp;
				hs.Score = hs.Score * 0.9f + (alt ? 0.1f : 0.0f);
				hs.Ex = ex; hs.Ey = ey;
				const bool was = hs.Alt;
				if(!hs.Alt && hs.Score > 0.4f) hs.Alt = true; else if(hs.Alt && hs.Score < 0.15f) hs.Alt = false;
				if(stabMode == 2 && was != hs.Alt) MessageManager::Log(std::string("[HD-M7WORLD] stabilize=auto, vue ") + std::to_string(vw + 1) + (hs.Alt ? " : alternance d'une image a l'autre detectee, camera moyennee" : " : plus d'alternance, camera directe"));
			}
			if(cont && hs.N >= 1) { hs.P2x = pv.Cx; hs.P2y = pv.Cy; }
			hs.N = cont ? std::min(hs.N + 1, 3) : 1;
			const bool stabOn = stabMode == 3 || (stabMode == 2 && hs.Alt);
			if(stabOn && cont) {
				zn.HorizonW = (cur.H + pv.H) * 0.5; zn.FocalW = (cur.F + pv.F) * 0.5; zn.HeightW = (cur.Ht + pv.Ht) * 0.5; zn.AxisXW = (cur.Ax + pv.Ax) * 0.5;
				zn.CxW = (cur.Cx + pv.Cx) * 0.5; zn.CyW = (cur.Cy + pv.Cy) * 0.5;
				double fx = cur.Fx + pv.Fx, fy = cur.Fy + pv.Fy, fm = std::sqrt(fx * fx + fy * fy);
				double rx = cur.Rx + pv.Rx, ry = cur.Ry + pv.Ry, rm = std::sqrt(rx * rx + ry * ry);
				if(fm > 1e-9 && rm > 1e-9) { zn.FxW = fx / fm; zn.FyW = fy / fm; zn.RxW = rx / rm; zn.RyW = ry / rm; }
			}
			pv = cur;
		}
	}
	// image vide (floor=off sans <m7img>) : gardee seulement sur les lignes floor=off qui gardent les <m7tiles>
	if(m7TilesOnlyWanted) {
		anyMode7 = false;
		for(uint32_t y = 0; y < cropHeight; y++) {
			if(m7Lines[y].Img == &s_m7TilesOnlyImg && (m7FloorOff.empty() || m7FloorOff[y] != 1)) m7Lines[y].Img = nullptr;
			if(m7Lines[y].Img) anyMode7 = true;
		}
	}

	// ====================================================================
	// <m7model> : PREPARATION (sequentielle) - placement, mouvement et animation des modeles 3D par vue
	// Repere : OBJ / glTF (x, y vers le haut, z) -> carte (u = x, hauteur = y, v = z), meme orientation.
	// Placement = matrice 3x4 (echelle, origine, balancement, cap, position, hauteur) ; animation glTF =
	// palette d'os calculee une fois par modele et par frame. Memes donnees pour le GPU et le processeur.
	// ====================================================================
	struct MVert { float X, Y, W, GR, U, V, L; }; // ecran HD, 1/profondeur, ligne du sol, texture, lumiere
	struct MTriDraw { MVert P[3]; const SnesHdModelMaterial* M; float A; };
	auto& hdModels = _framePack->M7Models;
	std::vector<std::vector<MTriDraw>> mdDraws(m7Views.size());
	bool mdOn = false;
	// <m7model> sur la carte graphique (SnesHdGpu) si disponible et non desactive par <gpu3d>off
	// <m7skybox> : ciel 3D de cette image (dessine par la carte graphique avec les modeles)
	SnesHdGpuSky m7sky;
	const bool m7skyOn = !m7Views.empty() && SnesHdM7SkyPrepare(*_framePack, m7sky);
	const bool mdUseGpu = (!hdModels.empty() || m7skyOn) && !m7Views.empty() && _framePack->Gpu3D && SnesHdGpu::Get().Available();
	std::vector<SnesHdGpuView> gpuViews;
	static std::vector<uint32_t> s_gpuColor;
	static std::vector<float> s_gpuGround;
	// <m7world> / modeles GPU : tampons PBO projetes (MapModels), lus sur place par la composition
	const uint32_t* gpuMapC = nullptr; const float* gpuMapG = nullptr; int gpuMapW = 0, gpuMapH = 0;
	bool gpuModelsOn = false;
	bool gpuWorldLit = false; // <m7world> eclaire par la carte graphique a cette image
	int gpuRx0 = 1 << 30, gpuRy0 = 1 << 30, gpuRx1 = -1, gpuRy1 = -1; // rectangle utile (pixels HD)
	if(mdUseGpu) gpuViews.resize(m7Views.size());
	std::vector<std::vector<float>> mdPalettes(hdModels.size()); // os animes de chaque modele (cette frame)
	if(!hdModels.empty() && !m7Views.empty()) {
		const float mdTime = (float)_framePack->ScreenInfo.FrameNumber / 60.0f;
		const float kDeg = 0.01745329f;
		// lumiere fixe dans le monde : du nord-ouest, en hauteur (u, v, h)
		const float lx = -0.45f, lv = -0.35f, lh = 0.82f;
		const float ln = std::sqrt(lx * lx + lv * lv + lh * lh);
		std::vector<char> mdActive(hdModels.size(), 0);
		for(size_t mi = 0; mi < hdModels.size(); mi++) {
			SnesHdM7ModelInfo& md = *hdModels[mi];
			if(!md.Mesh || !md.MatchesCondition()) continue;
			mdActive[mi] = 1;
			if(md.Mesh->Rig) md.Mesh->Rig->Evaluate(md.Anim, (mdTime + md.TimeOffset) * md.AnimSpeed, mdPalettes[mi]);
		}
		for(size_t vw = 0; vw < m7Views.size(); vw++) {
			const SnesHdM7Zone& zn = m7Zones[m7Views[vw]];
			const uint32_t viewMap = m7Lines[zn.Y1].Img ? m7Lines[zn.Y1].Ref.M7MapHash : 0;
			std::vector<MTriDraw>& dl = mdDraws[vw];
			// <m7world> actif dans cette vue : les <m7model> (world=on) prennent sa camera, son eclairage et ses ombres
			bool worldInView = false;
			for(size_t mi = 0; mi < hdModels.size() && !worldInView; mi++) {
				if(mdActive[mi] && hdModels[mi]->World && hdModels[mi]->Lit3D && SnesHdMapMatch(hdModels[mi]->AnyMap, hdModels[mi]->MapHashes, hdModels[mi]->MapHash, viewMap)) worldInView = true;
			}
			for(size_t mi = 0; mi < hdModels.size(); mi++) {
				if(!mdActive[mi]) continue;
				SnesHdM7ModelInfo& md = *hdModels[mi];
				if(!SnesHdMapMatch(md.AnyMap, md.MapHashes, md.MapHash, viewMap)) continue;
				const SnesHdModelMesh& mesh = *md.Mesh;
				const std::vector<float>* pal = (mesh.Rig && !mdPalettes[mi].empty()) ? &mdPalettes[mi] : nullptr;
				// <m7world> : centre de la boite en (x, z), y = 0 du modele au sol
				const float ox = md.World ? md.FitCx : (md.KeepOrigin ? 0.0f : (mesh.MinX + mesh.MaxX) * 0.5f);
				const float oy = md.World ? md.FitGround : (md.KeepOrigin ? 0.0f : mesh.MinY);
				const float oz = md.World ? md.FitCz : (md.KeepOrigin ? 0.0f : (mesh.MinZ + mesh.MaxZ) * 0.5f);
				const float t = mdTime + md.TimeOffset;
				float sprYaw = 0.0f; // <m7model>sprite= : cap du kart (degres, meme convention que rotation=)
				float sprScaleMul = 1.0f; // <m7model>sprite=,fit=sprite : echelle de cette instance (hauteur du sprite)
				auto place = [&](double u0, double v0) {
					// --- mouvement : trajet, cap, rotation continue, flottement, balancement ---
					float pu = 0, pv = 0, ph = 0, du = 0, dv = 1;
					const bool onPath = md.Path.size() >= 2 && md.PathLen > 0;
					if(onPath) md.EvalPath(t, pu, pv, ph, du, dv);
					double bu = onPath ? (md.OnTile ? u0 + pu : pu) : u0;
					double bv = onPath ? (md.OnTile ? v0 + pv : pv) : v0;
					float yawDeg = md.Rotation + md.Spin * t + sprYaw;
					if(onPath && md.PathOrient && (du != 0 || dv != 0)) yawDeg += std::atan2(-du, dv) / kDeg; // avant du modele (+z) dans le sens de la marche
					const float roll = md.SwayAmp != 0 ? md.SwayAmp * kDeg * std::sin(6.2831853f * md.SwayFreq * t) : 0.0f;
					const float bob = md.BobAmp != 0 ? md.BobAmp * std::sin(6.2831853f * md.BobFreq * t) : 0.0f;
					double U0 = zn.LargeMap ? bu : bu + 1024.0 * std::round((zn.Cx - bu) / 1024.0);
					double V0 = zn.LargeMap ? bv : bv + 1024.0 * std::round((zn.Cy - bv) / 1024.0);
					if(md.World && (!md.WorldX.Empty() || !md.WorldY.Empty())) {
						// <m7world> sur une carte en streaming : texel de la carte = monde modulo 1024 ; la position du joueur (RAM) donne le bloc
						// de 1024 ou est la camera : monde de la camera = Cx + 1024 x arrondi((joueur - Cx) / 1024), puis point du monde -> carte.
						float rx = 0.0f, ry = 0.0f;
						const bool okX = !md.WorldX.Empty() && _framePack->EvalWatchExpr(md.WorldX, rx);
						const bool okY = !md.WorldY.Empty() && _framePack->EvalWatchExpr(md.WorldY, ry);
						const double camWx = okX ? zn.Cx + 1024.0 * std::round(((double)rx - zn.Cx) / 1024.0) : zn.Cx;
						const double camWy = okY ? zn.Cy + 1024.0 * std::round(((double)ry - zn.Cy) / 1024.0) : zn.Cy;
						if(!md.WorldX.Empty()) U0 = bu - (camWx - zn.Cx);
						if(!md.WorldY.Empty()) V0 = bv - (camWy - zn.Cy);
						if(md.Debug && (_framePack->ScreenInfo.FrameNumber % 120) == 0) {
							char b[256];
							snprintf(b, sizeof(b), "[HD-M7WORLD] camera carte %.0f,%.0f ; joueur RAM %s%.0f,%s%.0f ; camera monde %.0f,%.0f", zn.Cx, zn.Cy,
								okX ? "" : "?", rx, okY ? "" : "?", ry, camWx, camWy);
							MessageManager::Log(b);
						}
					} else if(md.World && md.Debug && (_framePack->ScreenInfo.FrameNumber % 120) == 0) {
						char b[160];
						snprintf(b, sizeof(b), "[HD-M7WORLD] camera carte %.0f,%.0f (texels)", zn.Cx, zn.Cy);
						MessageManager::Log(b);
					}
					const float hBase = md.Elevation + ph + bob;
					// matrice : (u, v, h) = M x (x, y, z, 1)
					const float s = md.Scale * sprScaleMul, cy = std::cos(yawDeg * kDeg), sy = std::sin(yawDeg * kDeg), cro = std::cos(roll), sro = std::sin(roll);
					float M[12] = {
						s * cy * cro, -s * cy * sro, -s * sy, 0,
						s * sy * cro, -s * sy * sro,  s * cy, 0,
						s * sro,       s * cro,       0,      0 };
					if(md.World) { // <m7world> : echelle par axe (sizex= / sizey=) et miroir (mirror=)
						const float kx = md.MirrorX ? -md.KX : md.KX, kz = md.MirrorZ ? -md.KZ : md.KZ;
						M[0] *= kx; M[4] *= kx; M[8] *= kx; M[2] *= kz; M[6] *= kz; M[10] *= kz;
					}
					M[3] = (float)U0 - (M[0] * ox + M[1] * oy + M[2] * oz);
					M[7] = (float)V0 - (M[4] * ox + M[5] * oy + M[6] * oz);
					M[11] = hBase - (M[8] * ox + M[9] * oy + M[10] * oz);
					auto xf = [&](const float* p, double& u, double& w, double& h) {
						u = M[0] * p[0] + M[1] * p[1] + M[2] * p[2] + M[3];
						w = M[4] * p[0] + M[5] * p[1] + M[6] * p[2] + M[7];
						h = M[8] * p[0] + M[9] * p[1] + M[10] * p[2] + M[11];
					};
					// fondu pres de la ligne la plus lointaine (comme les panneaux)
					double asx, asy, appt;
					float fade = 1.0f;
					if(!md.World && zn.Project(U0, V0, 0.0, asx, asy, appt)) fade = std::clamp((float)(asy - zn.Y0) / 6.0f, 0.0f, 1.0f);
					if(fade <= 0.003f) return; // <m7world> : jamais estompe (son centre peut etre loin ou derriere la camera)
					if(mdUseGpu) {
						// la carte graphique projette elle-meme les sommets (meme table que ce code)
						SnesHdGpuInstance gi;
						gi.Mesh = &mesh; gi.Ambient = md.Ambient; gi.Fade = fade; gi.Palette = pal;
						gi.Pinhole = md.World && md.Pinhole; // stenope de toute la zone (HasPinW), sinon table
						gi.FarDist = md.World ? md.DrawDist : 0.0f; // distance= : objets du monde affiches au-dela de la ligne la plus lointaine
						gi.Lit3D = md.World && md.Lit3D;
						gi.CastShadow = gi.Lit3D;
						if(!md.World && worldInView && md.WorldMode) {
							// <m7model> pose dans le monde 3D : camera ajustee, eclairage par pixel, ombres recues ; ombre portee s'il est
							// immobile (la carte d'ombre est gardee), sinon ombre douce a son pied (pas de carte refaite a chaque image)
							gi.Pinhole = true; gi.Lit3D = true;
							const bool still = !md.OnSprite && md.Path.size() < 2 && md.Spin == 0.0f && md.BobAmp == 0.0f && md.SwayAmp == 0.0f && !(mesh.Rig && md.Anim >= 0);
							gi.CastShadow = md.CastShadowMode == 1 || (md.CastShadowMode == 2 && still);
							if(!gi.CastShadow && md.CastShadowMode != 0) {
								gi.BlobU = (float)(U0 - zn.Cx); gi.BlobV = (float)(V0 - zn.Cy);
								gi.BlobR = 0.5f * md.Scale * std::max(mesh.MaxX - mesh.MinX, mesh.MaxZ - mesh.MinZ);
							}
						}
						memcpy(gi.Model, M, sizeof(M));
						gi.Model[3] -= (float)zn.Cx; gi.Model[7] -= (float)zn.Cy; // relatif a la camera (precision)
						// rectangle d'ecran occupe : coins de la boite englobante (elargie si animee) projetes
						const float grow = mesh.Rig ? 0.25f : 0.0f;
						const float ex = (mesh.MaxX - mesh.MinX) * grow, ey = (mesh.MaxY - mesh.MinY) * grow, ez = (mesh.MaxZ - mesh.MinZ) * grow;
						bool anyCorner = false, partial = false;
						float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
						for(int c = 0; c < 8; c++) {
							float pc[3] = { (c & 1) ? mesh.MaxX + ex : mesh.MinX - ex, (c & 2) ? mesh.MaxY + ey : mesh.MinY - ey, (c & 4) ? mesh.MaxZ + ez : mesh.MinZ - ez };
							double u, w, hh;
							xf(pc, u, w, hh);
							double sx, sy, ppt;
							if(!zn.Project(u, w, hh, sx, sy, ppt) || zn.DepthOf(u, w) < 2.0) { partial = true; continue; }
							float hx = (float)((sx + dstX) * scale), hy = (float)((sy + dstY) * scale);
							bx0 = std::min(bx0, hx); bx1 = std::max(bx1, hx); by0 = std::min(by0, hy); by1 = std::max(by1, hy);
							anyCorner = true;
						}
						const int areaTop = (zn.AreaY0 + (int)dstY) * (int)scale, areaBot = (zn.AreaY1 + 1 + (int)dstY) * (int)scale - 1;
						if(md.World) { partial = true; anyCorner = false; } // <m7world> : toute la zone Mode 7
						if(partial) { bx0 = 0; bx1 = (float)outWidth - 1; by0 = (float)areaTop; if(!anyCorner) by1 = (float)areaBot; }
						const float margin = 4.0f * (float)scale;
						if(bx1 + margin < 0 || bx0 - margin > (float)outWidth || by1 + margin < (float)areaTop || by0 - margin > (float)areaBot) return; // hors ecran
						gpuRx0 = std::min(gpuRx0, (int)std::floor(bx0 - margin)); gpuRx1 = std::max(gpuRx1, (int)std::ceil(bx1 + margin));
						gpuRy0 = std::min(gpuRy0, std::max(areaTop, (int)std::floor(by0 - margin)));
						gpuRy1 = std::max(gpuRy1, std::min(areaBot, (int)std::ceil(by1 + margin)));
						gpuViews[vw].Instances.push_back(gi);
						return;
					}
					// --- moteur processeur ---
					for(const SnesHdModelTri& tr : mesh.Tris) {
						const SnesHdModelMaterial& mat = mesh.Mats[std::clamp(tr.Mat, 0, (int)mesh.Mats.size() - 1)];
						const float a = mat.Alpha * fade;
						if(a <= 0.003f) continue;
						MTriDraw d; d.M = &mat; d.A = a;
						bool ok = true;
						for(int k = 0; k < 3 && ok; k++) {
							float p[3] = { tr.P[k][0], tr.P[k][1], tr.P[k][2] }, n[3] = { tr.N[k][0], tr.N[k][1], tr.N[k][2] };
							if(pal) {
								// os animes : somme ponderee des matrices
								float q[3] = { 0, 0, 0 }, m3[3] = { 0, 0, 0 };
								for(int j = 0; j < 4; j++) {
									const float wgt = tr.Wt[k][j];
									if(wgt <= 0) continue;
									const float* B = &(*pal)[(size_t)tr.J[k][j] * 12];
									for(int r = 0; r < 3; r++) {
										q[r] += wgt * (B[r * 4] * p[0] + B[r * 4 + 1] * p[1] + B[r * 4 + 2] * p[2] + B[r * 4 + 3]);
										m3[r] += wgt * (B[r * 4] * n[0] + B[r * 4 + 1] * n[1] + B[r * 4 + 2] * n[2]);
									}
								}
								memcpy(p, q, sizeof(q)); memcpy(n, m3, sizeof(m3));
							}
							double u, w, h;
							xf(p, u, w, h);
							double sx, sy, ppt;
							if(!zn.Project(u, w, h, sx, sy, ppt)) { ok = false; break; }
							double D = zn.DepthOf(u, w);
							if(D < 2.0) { ok = false; break; }
							float nu = M[0] * n[0] + M[1] * n[1] + M[2] * n[2], nv = M[4] * n[0] + M[5] * n[1] + M[6] * n[2], nh = M[8] * n[0] + M[9] * n[1] + M[10] * n[2];
							float nl = std::sqrt(nu * nu + nv * nv + nh * nh);
							float dotL = nl > 1e-6f ? std::abs(nu * lx + nv * lv + nh * lh) / (nl * ln) : 1.0f; // deux faces
							MVert& mv = d.P[k];
							mv.X = (float)((sx + dstX) * scale); mv.Y = (float)((sy + dstY) * scale);
							mv.W = (float)(1.0 / D);
							mv.GR = (float)(sy + h * ppt);
							mv.U = tr.UV[k][0]; mv.V = tr.UV[k][1];
							mv.L = md.Ambient + (1.0f - md.Ambient) * dotL;
						}
						if(!ok) continue;
						float minX = std::min({ d.P[0].X, d.P[1].X, d.P[2].X }), maxX = std::max({ d.P[0].X, d.P[1].X, d.P[2].X });
						if(maxX < 0 || minX > (float)outWidth) continue;
						dl.push_back(d);
					}
				};
				if(md.OnTile && !md.TileHashes.empty()) {
					// tile=H1|H2|.. : cases voisines (8 directions) portant une de ces tiles = un bloc ; un modele au centre de chaque bloc
					// (le meme bloc pose dans les 4 orientations sur la piste : une seule ligne avec les hashs des 4 versions)
					if(m7CellHash.empty()) continue;
					std::vector<std::pair<double, double>> blocks;
					SnesHdM7TileBlocks(m7CellHash, md.TileHashes, md.TileBlock, blocks);
					for(const auto& bc : blocks) place(bc.first, bc.second);
				} else if(md.OnTile) {
					if(m7CellHash.empty()) continue;
					for(size_t c = 0; c < m7CellHash.size(); c++) {
						if(m7CellHash[c] == md.TileHash) place((double)((c % 128) * 8 + 4), (double)((c / 128) * 8 + 4));
					}
				} else if(md.OnSprite) {
					// un modele par groupe de sprites reconnu dans cette vue : point du sol sous le milieu du bas du groupe
					const uint32_t frameS = _framePack->ScreenInfo.FrameNumber;
					const bool pinW = worldInView && md.WorldMode && zn.HasPinW;
					int nS = 0;
					for(const SprGroup& g : sprGroups) {
						if(g.Rule != (int)mi) continue;
						const double fx = (g.BX0 + g.BX1) * 0.5, fy = g.BY1; // milieu du bas du dessin (pixels opaques des tiles HD)
						if(fy < (double)zn.AreaY0 || fy > (double)(zn.AreaY1 + 2)) continue; // autre vue
						double U = 0, V = 0;
						if(pinW) {
							// camera du monde 3D (meme projection que le modele) : D = focale x hauteur / (y - horizon)
							const double den = fy - zn.HorizonW;
							if(den < 0.5) continue;
							const double D = zn.FocalW * zn.HeightW / den, L = (fx - zn.AxisXW) * D / zn.FocalW;
							U = zn.CxW + zn.FxW * D + zn.RxW * L; V = zn.CyW + zn.FyW * D + zn.RyW * L;
						} else if(!zn.Unproject(fx, std::min(fy, (double)zn.Y1 + 0.99), U, V)) {
							continue;
						}
						// cap : suivi du groupe d'une image a l'autre (le plus proche, 64 texels au plus)
						SnesHdM7ModelInfo::SprTrack* tr = nullptr;
						double best = 64.0 * 64.0;
						if(md.SprStatic) {
							// objets immobiles proches les uns des autres (tuyaux) : rayon = 3 pixels SNES a cette distance, 16 a 64 texels
							const double Dm = std::max(8.0, (U - zn.Cx) * zn.Fx + (V - zn.Cy) * zn.Fy);
							const double f = (pinW ? zn.FocalW : zn.Focal) > 1.0 ? (pinW ? zn.FocalW : zn.Focal) : 128.0;
							const double rr = std::clamp(3.0 * Dm / f, 16.0, 64.0);
							best = rr * rr;
						}
						for(auto& k : md.SprTracks) {
							if(frameS - k.Frame > 10) continue;
							if(k.Frame == frameS) continue; // deja pris par un autre groupe de cette image
							const double dd = (k.U - U) * (k.U - U) + (k.V - V) * (k.V - V);
							if(dd < best) { best = dd; tr = &k; }
						}
						if(!tr) { md.SprTracks.push_back({}); tr = &md.SprTracks.back(); tr->RefU = U; tr->RefV = V; }
						tr->U = U; tr->V = V; tr->Frame = frameS;
						if(md.SprStatic) {
							// objet immobile : moyenne des positions vues, ponderee par la proximite (un pixel SNES au loin = plusieurs texels)
							const double Dd = std::max(8.0, (U - zn.Cx) * zn.Fx + (V - zn.Cy) * zn.Fy);
							const double w = 1.0 / (Dd * Dd);
							tr->SumW += w; tr->SumU += w * U; tr->SumV += w * V;
							U = tr->SumU / tr->SumW; V = tr->SumV / tr->SumW;
							tr->U = U; tr->V = V;
						}
						auto yawOf = [&](double du, double dv) { return (float)(std::atan2(-du, dv) / kDeg); }; // avant du modele (+z) vers (du, dv)
						if(md.HeadingMode == 3) {
							tr->Yaw = 0.0f; tr->HasYaw = true; // rotation= seule
						} else if(md.HeadingMode == 1) {
							tr->Yaw = yawOf(pinW ? zn.FxW : zn.Fx, pinW ? zn.FyW : zn.Fy); tr->HasYaw = true;
						} else if(md.HeadingMode == 2) {
							float hv = 0.0f;
							if(_framePack->EvalWatchExpr(md.HeadingExpr, hv)) {
								const double a = (double)hv / (double)md.HeadingUnit * 6.283185307179586; // boussole : 0 = nord (-v), quart de tour = est (+u)
								tr->Yaw = yawOf(std::sin(a), -std::cos(a)); tr->HasYaw = true;
							}
						} else {
							const double mu = U - tr->RefU, mv = V - tr->RefV;
							if(mu * mu + mv * mv > 9.0) { // 3 texels parcourus : nouveau sens de marche, lisse
								const float target = yawOf(mu, mv);
								if(!tr->HasYaw) tr->Yaw = target;
								else { float dlt = target - tr->Yaw; while(dlt > 180.0f) dlt -= 360.0f; while(dlt < -180.0f) dlt += 360.0f; tr->Yaw += dlt * 0.5f; }
								tr->HasYaw = true; tr->RefU = U; tr->RefV = V;
							}
							if(!tr->HasYaw) { tr->Yaw = yawOf(pinW ? zn.FxW : zn.Fx, pinW ? zn.FyW : zn.Fy); } // a l'arret au depart : face a la camera
						}
						sprYaw = tr->Yaw;
						if(md.SprFit) {
							// taille = hauteur visible du sprite convertie en texels a cette distance (pixels SNES par texel au pied)
							double ppt = 0.0;
							if(pinW) ppt = (fy - zn.HorizonW) / zn.HeightW; // focale / D
							else ppt = zn.InvAt(std::min(fy, (double)zn.Y1 + 0.99));
							const float mh = (mesh.MaxY - mesh.MinY) * md.Scale;
							if(ppt > 1e-6 && mh > 1e-6f) sprScaleMul = (float)((g.BY1 - g.BY0) / ppt) / mh;
						}
						place(U, V);
						sprScaleMul = 1.0f;
						nS++;
					}
					sprYaw = 0.0f;
					md.SprTracks.erase(std::remove_if(md.SprTracks.begin(), md.SprTracks.end(), [&](const SnesHdM7ModelInfo::SprTrack& k) { return frameS - k.Frame > 60; }), md.SprTracks.end());
					if(md.Debug && (frameS % 120) == 0) MessageManager::Log("[HD-M7SPRITE] " + md.File + ", vue " + std::to_string(vw + 1) + " : " + std::to_string(nS) + " sprite(s) remplace(s), " + std::to_string(md.SprTracks.size()) + " suivi(s)");
				} else {
					place(md.X, md.Y);
				}
			}
			if(!dl.empty()) mdOn = true;
		}
	}
	if(mdUseGpu) {
		bool any = false;
		for(size_t vw = 0; vw < gpuViews.size(); vw++) {
			const SnesHdM7Zone& zn = m7Zones[m7Views[vw]];
			gpuViews[vw].Zone = &zn;
			gpuViews[vw].ClipY0 = std::max(0, (zn.AreaY0 + (int)dstY) * (int)scale);
			gpuViews[vw].ClipY1 = std::min((int)hdHeight - 1, (zn.AreaY1 + 1 + (int)dstY) * (int)scale - 1);
			if(!gpuViews[vw].Instances.empty()) any = true;
			// <m7world> : lumieres, soleil, ombres (donnees de l'image precedente, reprojetees)
			{
				const SnesHdM7ModelInfo* wm = nullptr;
				for(const auto& mdp : hdModels) { if(mdp && mdp->World && mdp->Lit3D && mdp->Mesh && mdp->MatchesCondition()) { wm = mdp.get(); break; } }
				bool anyLit = false;
				for(const SnesHdGpuInstance& gi : gpuViews[vw].Instances) { if(gi.Lit3D) { anyLit = true; break; } }
				if(wm && anyLit) {
					SnesHdGpuWorldLight& Lt = gpuViews[vw].Lit;
					const SnesHdM7LitCache& cc = s_m7Lit[std::min<size_t>(vw, 1)];
					Lt.On = true;
					Lt.Amb = wm->Ambient;
					for(int k = 0; k < 3; k++) { Lt.Sun[k] = cc.Sun[k]; Lt.SunCol[k] = cc.SunRGB[k] * (cc.SunI / 0.5f) * (1.0f - wm->Ambient); }
					Lt.Shadow = wm->SunShadow && cc.Sun[2] > 0.05f; Lt.ShadowOp = wm->ShadowOp; Lt.ShadowHalf = 768.0f;
					Lt.Cam[0] = zn.HasPinW ? (float)(zn.CxW - zn.Cx) : 0.0f; Lt.Cam[1] = zn.HasPinW ? (float)(zn.CyW - zn.Cy) : 0.0f;
					Lt.Cam[2] = (float)(zn.HasPinW ? zn.HeightW : zn.Height);
					// 16 lumieres les plus proches de la camera
					std::vector<SnesHdGpuLight> ls = cc.Lights;
					for(SnesHdGpuLight& l : ls) { l.U -= (float)zn.Cx; l.V -= (float)zn.Cy; }
					std::sort(ls.begin(), ls.end(), [](const SnesHdGpuLight& a, const SnesHdGpuLight& b) { return a.U * a.U + a.V * a.V < b.U * b.U + b.V * b.V; });
					if(ls.size() > 16) ls.resize(16);
					Lt.Lights = std::move(ls);
					// <m7model> mobiles : ombre douce a leur pied, decalee a l'oppose du soleil
					{
						const float shl0 = std::sqrt(cc.Sun[0] * cc.Sun[0] + cc.Sun[1] * cc.Sun[1]);
						for(const SnesHdGpuInstance& gi : gpuViews[vw].Instances) {
							if(gi.BlobR <= 0.0f || Lt.Blobs.size() >= 96) continue;
							float ou = 0.0f, ov = 0.0f;
							if(shl0 > 1e-4f) { ou = -cc.Sun[0] / shl0 * gi.BlobR * 0.5f; ov = -cc.Sun[1] / shl0 * gi.BlobR * 0.5f; }
							Lt.Blobs.push_back(gi.BlobU + ou); Lt.Blobs.push_back(gi.BlobV + ov); Lt.Blobs.push_back(gi.BlobR);
						}
					}
					// ombres des sprites : point du sol sous les pieds, rayon = demi-largeur en texels, decale a l'oppose du soleil
					if(wm->SpriteShadow) {
						Lt.BlobOp = wm->SpriteShadowOp;
						const float shl = std::sqrt(cc.Sun[0] * cc.Sun[0] + cc.Sun[1] * cc.Sun[1]);
						const int n = zn.Count();
						for(size_t b = 0; b + 2 < cc.Feet.size() && Lt.Blobs.size() < 96; b += 3) {
							const double sx = (double)cc.Feet[b], sy = (double)cc.Feet[b + 1] - 0.5;
							if(sy < zn.Y0 || sy > zn.Y1 + 1) continue;
							double u, w2;
							if(!zn.Unproject(sx, std::min(sy, (double)zn.Y1), u, w2)) continue;
							const double inv = zn.Inv[(size_t)std::clamp((int)sy - zn.Y0, 0, n - 1)];
							if(inv <= 1e-6) continue;
							const float r = (float)(cc.Feet[b + 2] / inv);
							float ou = 0.0f, ov = 0.0f;
							if(shl > 1e-4f) { ou = -cc.Sun[0] / shl * r * 0.5f; ov = -cc.Sun[1] / shl * r * 0.5f; }
							Lt.Blobs.push_back((float)(u - zn.Cx) + ou); Lt.Blobs.push_back((float)(w2 - zn.Cy) + ov); Lt.Blobs.push_back(r * 1.1f);
						}
					}
					gpuWorldLit = true;
				}
			}
			if(m7skyOn) { // ciel : lignes de la vue au-dessus de la premiere ligne du sol Mode 7
				gpuViews[vw].SkyY0 = gpuViews[vw].ClipY0;
				gpuViews[vw].SkyY1 = std::min(gpuViews[vw].ClipY1, (zn.Y0 + (int)dstY) * (int)scale - 1);
				if(gpuViews[vw].SkyY1 >= gpuViews[vw].SkyY0) {
					any = true;
					gpuRx0 = 0; gpuRx1 = (int)outWidth - 1;
					gpuRy0 = std::min(gpuRy0, gpuViews[vw].SkyY0); gpuRy1 = std::max(gpuRy1, gpuViews[vw].SkyY1);
				}
			}
		}
		gpuRx0 = std::max(gpuRx0, 0); gpuRy0 = std::max(gpuRy0, 0);
		gpuRx1 = std::min(gpuRx1, (int)outWidth - 1); gpuRy1 = std::min(gpuRy1, (int)hdHeight - 1);
		{ SnesHdPassTimer tmGpu(_gpuSubmitMs);
		if(any && gpuRx0 <= gpuRx1 && gpuRy0 <= gpuRy1 &&
			SnesHdGpu::Get().SubmitModels(gpuViews, outWidth, hdHeight, (float)scale, (float)dstX, (float)dstY,
				gpuRx0, gpuRy0, gpuRx1, gpuRy1, m7skyOn ? &m7sky : nullptr)) {
			gpuModelsOn = true;
			mdOn = true;
		}
		}
	}
	if(gpuWorldLit) s_m7WorldPx.assign((size_t)outWidth * hdHeight, 0);
	static std::vector<float> s_modelW; // 1/profondeur des pixels de modele (plus grand = plus proche)
	if(mdOn) s_modelW.assign((size_t)outWidth * hdHeight, 0.0f);

	// ====================================================================
	// <m7material> : PREPARATION - materiau de chaque case (tiles <m7tiles>) et de chaque ligne (grosse texture)
	// Tampons par pixel HD (ecrits par le rendu Mode 7, lus par la passe d'eclairage) :
	// normale (2 x int8), rugosite / metal / brillance, Z du Mode 7 (0 = pas de materiau), emissive.
	// ====================================================================
	std::vector<const SnesHdM7MaterialInfo*> cellMat, lineMat(cropHeight, nullptr);
	bool matOn = false, matEmisOn = false, matDebugLight = false;
	static std::vector<uint16_t> s_matN;
	static std::vector<uint32_t> s_matRM, s_matEm;
	static std::vector<uint8_t> s_matZ, s_matRow;
	{
		auto& hdMats = _framePack->M7Materials;
		if(!hdMats.empty()) {
			std::unordered_map<uint32_t, const SnesHdM7MaterialInfo*> byTile;
			std::vector<SnesHdM7MaterialInfo*> imgMats;
			for(auto& um : hdMats) {
				if(!um->MatchesCondition()) continue;
				if(um->OnImg) imgMats.push_back(um.get());
				else if(!byTile.count(um->TileHash)) byTile[um->TileHash] = um.get();
				if(um->Emissive.Valid()) matEmisOn = true;
				if(um->Debug == 2) matDebugLight = true;
			}
			if(!byTile.empty() && !m7CellHash.empty()) {
				cellMat.assign(128 * 128, nullptr);
				for(size_t c = 0; c < m7CellHash.size(); c++) {
					auto it = byTile.find(m7CellHash[c]);
					if(it != byTile.end()) { cellMat[c] = it->second; matOn = true; }
				}
			}
			for(uint32_t yy = 0; yy < cropHeight; yy++) {
				if(!m7Lines[yy].Img) continue;
				for(auto* m : imgMats) {
					if(!SnesHdMapMatch(m->AnyMap, m->MapHashes, m->MapHash, m7Lines[yy].Ref.M7MapHash)) continue;
					lineMat[yy] = m; matOn = true; break;
				}
			}
		}
		if(matOn) {
			const size_t n = (size_t)outWidth * hdHeight;
			s_matZ.assign(n, 0); s_matN.resize(n); s_matRM.resize(n); s_matRow.assign(hdHeight, 0);
			if(matEmisOn) s_matEm.assign(n, 0);
		}
	}

	// ====================================================================
	// <m7LiquidBackground> : PREPARATION (sequentielle) - liquide de chaque ligne Mode 7 + sa vue
	// ====================================================================
	std::vector<const SnesHdM7LiquidInfo*> lineLiquid(cropHeight, nullptr);
	std::vector<const SnesHdM7Zone*> lineZone(cropHeight, nullptr);
	const float liqTime = (float)_framePack->ScreenInfo.FrameNumber / 60.0f;
	bool liqOn = false;                       // un liquide est actif sur au moins une ligne
	static std::vector<uint16_t> s_liqCov;    // pixels HD de liquide visible : (Z du Mode 7 << 8) | couverture
	{
		auto& hdLiquids = _framePack->M7Liquids;
		if(!hdLiquids.empty()) {
			std::vector<char> liqOk(hdLiquids.size(), 0);
			for(size_t i = 0; i < hdLiquids.size(); i++) {
				liqOk[i] = hdLiquids[i]->MatchesCondition() ? 1 : 0;
				if(liqOk[i]) hdLiquids[i]->Build();
			}
			for(const SnesHdM7Zone& zn : m7Zones) {
				for(int yy = zn.Y0; yy <= zn.Y1; yy++) if(yy >= 0 && yy < (int)cropHeight) lineZone[yy] = &zn;
			}
			for(uint32_t yy = 0; yy < cropHeight; yy++) {
				if(!m7Lines[yy].Img) continue;
				const uint32_t mh = m7Lines[yy].Ref.M7MapHash;
				for(size_t i = 0; i < hdLiquids.size(); i++) {
					if(!liqOk[i]) continue;
					if(!SnesHdMapMatch(hdLiquids[i]->AnyMap, hdLiquids[i]->MapHashes, hdLiquids[i]->MapHash, mh)) continue;
					lineLiquid[yy] = hdLiquids[i].get();
					break;
				}
			}
		}
	}
	for(uint32_t yy = 0; yy < cropHeight; yy++) if(lineLiquid[yy]) { liqOn = true; break; }
	if(liqOn) s_liqCov.assign((size_t)outWidth * hdHeight, 0);
	// Table de sinus (1024 points, interpolation lineaire) : ~10x plus rapide que std::sin/cos ici
	static float s_sinTab[1025];
	static bool s_sinTabInit = false;
	if(!s_sinTabInit) { for(int i = 0; i <= 1024; i++) s_sinTab[i] = std::sin(6.2831853f * i / 1024.0f); s_sinTabInit = true; }
	auto fastSinCos = [](float ph, float& s, float& c) {
		float x = ph * (1024.0f / 6.2831853f);
		x -= 1024.0f * std::floor(x / 1024.0f);
		int i = (int)x; float f = x - (float)i; i &= 1023;
		s = s_sinTab[i] + (s_sinTab[i + 1] - s_sinTab[i]) * f;
		int j = (i + 256) & 1023; // cos = sin(x + pi/2)
		c = s_sinTab[j] + (s_sinTab[j + 1] - s_sinTab[j]) * f;
	};
	// Couleur du liquide en un point de la carte (u, v texels), k = texels de carte par pixel HD (finesse)
	auto liquidShade = [&](const SnesHdM7LiquidInfo& L, double u, double v, float k, const SnesHdM7Zone* zn, float texAlpha) -> uint32_t {
		const float t = liqTime;
		const float kTwoPi = 6.2831853f;
		// vagues : 3 trains d'ondes dans le monde, attenues quand ils deviennent plus fins que ~3 pixels HD
		static const float dirs[3][2] = { { 0.957f, 0.287f }, { -0.371f, 0.928f }, { 0.707f, -0.707f } };
		const float lens[3] = { 1.0f, 0.63f, 0.41f }, amps[3] = { 1.0f, 0.6f, 0.4f }, spd[3] = { 1.0f, 0.8f, 1.3f };
		float h = 0, du = 0, dv = 0, ampSum = 0;
		for(int i = 0; i < 3; i++) {
			const float lambda = L.Scale * lens[i];
			const float fade = std::clamp((lambda / std::max(k, 1e-4f) - 3.0f) / 6.0f, 0.0f, 1.0f);
			const float a = amps[i] * fade;
			ampSum += amps[i];
			if(a <= 0.0f) continue;
			const float f = kTwoPi / lambda;
			const float ph = (float)((u * dirs[i][0] + v * dirs[i][1]) * f) - t * L.Speed * spd[i] * f;
			float s, c;
			fastSinCos(ph, s, c);
			h += a * s;
			du += a * c * f * dirs[i][0]; dv += a * c * f * dirs[i][1];
		}
		h /= ampSum;
		const float slope = L.Waves * L.Scale / kTwoPi / ampSum;
		float nx = -du * slope, ny = -dv * slope, nz = 1.0f;
		const float nl = 1.0f / std::sqrt(nx * nx + ny * ny + nz * nz); nx *= nl; ny *= nl; nz *= nl;

		auto ch = [](uint32_t c, int sh) { return (float)((c >> sh) & 0xFF); };
		const float m = 0.5f + 0.5f * h;
		float r = ch(L.Deep, 16) + (ch(L.Color, 16) - ch(L.Deep, 16)) * m;
		float g = ch(L.Deep, 8) + (ch(L.Color, 8) - ch(L.Deep, 8)) * m;
		float b = ch(L.Deep, 0) + (ch(L.Color, 0) - ch(L.Deep, 0)) * m;

		// detail optionnel : texture repetee, deux couches qui glissent en sens oppose (mip selon la finesse)
		if(!L.Mips.empty()) {
			auto sampleTex = [&](double su, double sv) {
				const float texelsPerPx = k / L.TexScale * (float)L.MipW[0];
				int lvl = texelsPerPx > 1.0f ? (int)std::floor(std::log2(texelsPerPx)) : 0;
				lvl = std::clamp(lvl, 0, (int)L.Mips.size() - 1);
				const int w = (int)L.MipW[lvl], hh = (int)L.MipH[lvl];
				double fu = su / L.TexScale, fv = sv / L.TexScale;
				fu -= std::floor(fu); fv -= std::floor(fv);
				int ix = std::clamp((int)(fu * w), 0, w - 1), iy = std::clamp((int)(fv * hh), 0, hh - 1);
				return L.Mips[lvl][(size_t)iy * w + ix];
			};
			const double off = (double)t * L.Speed * 0.5;
			uint32_t c1 = sampleTex(u + off, v + off * 0.3), c2 = sampleTex(u - off * 0.7, v + off);
			const float tr = (ch(c1, 16) + ch(c2, 16)) / 510.0f, tg = (ch(c1, 8) + ch(c2, 8)) / 510.0f, tb = (ch(c1, 0) + ch(c2, 0)) / 510.0f;
			r *= 0.5f + tr; g *= 0.5f + tg; b *= 0.5f + tb;
		}

		if(L.Lava) {
			// points chauds qui pulsent
			float ps, pc;
			fastSinCos(t * 2.1f + (float)(u * 0.05 + v * 0.031), ps, pc);
			const float hot = std::clamp((h - 0.35f) * 2.5f, 0.0f, 1.0f) * (0.75f + 0.25f * ps);
			r += (ch(L.Sky, 16) - r) * hot; g += (ch(L.Sky, 8) - g) * hot; b += (ch(L.Sky, 0) - b) * hot;
		} else {
			// direction de la camera (stenope de la vue) : reflet du ciel (angle rasant) et du soleil
			float vx = 0, vy = 0, vz = 1;
			if(zn && zn->HasPinhole) {
				vx = (float)(zn->Cx - u); vy = (float)(zn->Cy - v); vz = (float)zn->Height;
				const float vl = 1.0f / std::sqrt(vx * vx + vy * vy + vz * vz); vx *= vl; vy *= vl; vz *= vl;
			}
			const float ndv = std::max(0.0f, nx * vx + ny * vy + nz * vz);
			const float om = 1.0f - ndv;
			const float fres = L.Reflect * (0.04f + 0.96f * om * om * om);
			r += (ch(L.Sky, 16) - r) * fres; g += (ch(L.Sky, 8) - g) * fres; b += (ch(L.Sky, 0) - b) * fres;
			// soleil (devant, haut) : reflet = vue reflechie par la normale
			const float rx = 2.0f * ndv * nx - vx, ry = 2.0f * ndv * ny - vy, rz = 2.0f * ndv * nz - vz;
			const float sx = zn ? (float)zn->Fx * 0.55f : 0.0f, sy = zn ? (float)zn->Fy * 0.55f : -0.55f, sz = 0.83f;
			const float sp = std::max(0.0f, rx * sx + ry * sy + rz * sz);
			if(sp > 0.85f && L.Specular > 0.0f) { // sp^48 negligeable en dessous
				float p = sp * sp * sp;               // ^3
				p *= p; p *= p; p *= p; p *= p;       // ^48
				const float spec = L.Specular * p * 255.0f;
				r += spec; g += spec; b += spec;
			}
			// ecume : zones semi-transparentes de la texture (rivage)
			if(L.Foam > 0.0f && texAlpha > 0.01f) {
				const float band = std::clamp(texAlpha * 5.0f, 0.0f, 1.0f) * std::clamp((0.75f - texAlpha) * 3.0f, 0.0f, 1.0f);
				const float fo = L.Foam * band * (0.55f + 0.45f * h);
				r += (250.0f - r) * fo; g += (252.0f - g) * fo; b += (255.0f - b) * fo;
			}
		}
		return 0xFF000000 | ((uint32_t)std::clamp(r, 0.0f, 255.0f) << 16) | ((uint32_t)std::clamp(g, 0.0f, 255.0f) << 8) | (uint32_t)std::clamp(b, 0.0f, 255.0f);
	};

	// <Ignore2DOverlays> : tiles (HUD) et ressources (m7img, m7tiles, background) restant nettes pendant la distorsion <2DOverlay>
	std::vector<const SnesHdNoLightRule*> ign2dRules;
	for(auto& ur : _framePack->Ignore2DOverlaysRules) if(ur->MatchesCondition()) ign2dRules.push_back(ur.get());
	const bool ign2dOn = !ign2dRules.empty() || _framePack->HasIgnore2DResources;
	auto ign2dTile = [&](const SnesHdPackTileInfo* t) -> bool {
		if(ign2dRules.empty() || !t) return false;
		for(const SnesHdNoLightRule* r : ign2dRules) {
			if(t->MemoryHash != r->Hash) continue;
			if(r->AnyPalette || t->PaletteHash == 0xFFFFFFFF || t->PaletteHash == r->Palette) return true;
		}
		return false;
	};
	static std::vector<uint8_t> s_ign2D;
	if(ign2dOn) s_ign2D.assign((size_t)outWidth * hdHeight, 0);

	// ====================================================================
	// MODE 7 HD - PHASE 2 (parallele) : rendu d'une ligne SNES (= 'scale' lignes HD)
	// Filtrage : trilineaire ('bilinear') ou anisotrope ('anisotropic', jusqu'a 8 echantillons).
	// Unites : positions et pas en 8.8, en texels du niveau 0.
	// ====================================================================
	// tilesOnly (<m7world> floor=off) : seules les <m7tiles> sont rendues, dans s_m7TileCol (pas la grosse texture, pas de sortie directe)
	auto renderMode7Line = [&](uint32_t y, bool tilesOnly) {
		const M7Line& L = m7Lines[y];
		const bool m7LineIgn = ign2dOn && L.Img && L.Img->IsIgnored2D(); // <Ignore2DOverlays> : carte m7img entiere
		const SnesHdM7LiquidInfo* lineLiq = lineLiquid[y];
		const SnesHdM7Zone* lineZn = lineZone[y];
		const SnesHdPixelData& refM7Data = L.Ref;
		const SnesHdPixelData& nextRefM7Data = L.Next;
		SnesHdMode7Image* m7Img = L.Img;
		if(m7Img == &s_m7TilesOnlyImg && !tilesOnly) return; // image vide : rien a lire
		uint32_t snesY = y + srcY;
		uint32_t outY = y + dstY;

		SdColorCache sdColorRow[512] = {}; // indice = colonne SNES + wsM7
		uint32_t outScale = scale;
		const int32_t wsM7 = (int32_t)std::min<uint32_t>(wsExt, 128u); // bande 16:9 en colonnes SNES
		uint32_t imgScale = m7Img->Scale;
		uint32_t mapDim = 1024 * imgScale;
		// imgScale puissance de 2 : la division par pixel HD des <m7tiles> devient un decalage (-1 = division)
		int imgShift = -1;
		if(imgScale > 0 && (imgScale & (imgScale - 1)) == 0) { imgShift = 0; while((1u << imgShift) < imgScale) imgShift++; }
		// log2(echelle de la tile / echelle de la carte) : garde d'un pixel a l'autre tant que l'echelle ne change pas
		uint32_t tLogScale = 0; double tLog = 0.0;

		bool applyColorMath = !m7Img->IgnoreColorMath;
		uint8_t pixelZ = 20 + (refM7Data.SnesPriorityLevel * 4);
		if(refM7Data.IsHighPriority) pixelZ += 2;
		uint32_t baseSdColor = _calculatedPalette[refM7Data.BaseColor];

		for(uint32_t x = 0; x < cropWidth; x++) {
			uint32_t currentOffset = snesY * _baseFrameInfo.Width + x + srcX;
			uint32_t sdColor = _framePack->IsColorMathDisabled
				? baseSdColor
				: _calculatedPalette[cwPixel(snesY, x + srcX, ppuOutputBuffer[currentOffset])];
			sdColorRow[x + wsM7].color = sdColor;
			// Color math PAR PIXEL (couleur SD finale - couleur Mode 7 brute de ce pixel),
			// seulement si le Mode 7 est au premier plan (pas sous un sprite).
			const SnesHdPixelData& m7Px = hdBuffer[currentOffset];
			if(applyColorMath && (m7Px.IsMode7 || m7Px.IsMode7Tile) && !_framePack->IsColorMathDisabled) {
				uint32_t pxBase = _calculatedPalette[m7Px.BaseColor];
				sdColorRow[x + wsM7].diffR = ((sdColor >> 16) & 0xFF) - (int)((pxBase >> 16) & 0xFF);
				sdColorRow[x + wsM7].diffG = ((sdColor >> 8) & 0xFF) - (int)((pxBase >> 8) & 0xFF);
				sdColorRow[x + wsM7].diffB = (sdColor & 0xFF) - (int)(pxBase & 0xFF);
			} else {
				sdColorRow[x + wsM7].diffR = sdColorRow[x + wsM7].diffG = sdColorRow[x + wsM7].diffB = 0;
			}
		}

		const int numLevels = std::min((int)m7Img->Bitmap->Mipmaps.size(), 32);
		const uint32_t* levelPx[32];
		for(int lv = 0; lv < numLevels; lv++) {
			levelPx[lv] = (lv == 0) ? m7Img->Bitmap->PixelData.data() : m7Img->Bitmap->Mipmaps[lv].data();
		}
		const bool largeMap = refM7Data.M7LargeMap;
		const Mode7FilterMode filterMode = m7Img->FilterMode;
		static constexpr int kMaxAniso = 8;
		// Biais de niveau de detail (< 0 = plus net). -0.5 : compromis nettete / scintillement.
		static constexpr float kLodBias = -0.5f;

		auto addBilinear = [&](int32_t sX, int32_t sY, int lv, float w, float& aR, float& aG, float& aB, float& aA) {
			const uint32_t dim = mapDim >> lv;
			const uint32_t mask = dim - 1;
			const uint32_t* px = levelPx[lv];
			int32_t lX = (sX >> lv) - 128; // -128 : centre des texels
			int32_t lY = (sY >> lv) - 128;
			int32_t ix = lX >> 8, iy = lY >> 8;
			float fx = (lX & 0xFF) * (1.0f / 256.0f);
			float fy = (lY & 0xFF) * (1.0f / 256.0f);
			const float wq[4] = { (1 - fx) * (1 - fy) * w, fx * (1 - fy) * w, (1 - fx) * fy * w, fx * fy * w };
			const int32_t qx[4] = { ix, ix + 1, ix, ix + 1 };
			const int32_t qy[4] = { iy, iy, iy + 1, iy + 1 };
			for(int q = 0; q < 4; q++) {
				if(wq[q] <= 0.0f) continue;
				uint32_t c;
				if(largeMap) {
					if(qx[q] < 0 || qy[q] < 0 || qx[q] >= (int32_t)dim || qy[q] >= (int32_t)dim) continue;
					c = px[(size_t)qy[q] * dim + qx[q]];
				} else {
					c = px[(size_t)(qy[q] & mask) * dim + (qx[q] & mask)];
				}
				float a = (float)(c >> 24) * wq[q];
				if(a <= 0.0f) continue;
				aA += a;
				aR += ((c >> 16) & 0xFF) * a;
				aG += ((c >> 8) & 0xFF) * a;
				aB += (c & 0xFF) * a;
			}
		};

		// Chemin rapide de bilinearLight : un seul niveau, 4 lectures, poids entiers (fraction sur 8 bits).
		// Meme resultat que addBilinear avec w = 1 (couleur = moyenne ponderee par l'alpha), sans virgule flottante par texel.
		auto sampleLight = [&](int32_t sX, int32_t sY, int lv) -> uint32_t {
			const uint32_t dim = mapDim >> lv;
			const uint32_t mask = dim - 1;
			const uint32_t* px = levelPx[lv];
			const int32_t lX = (sX >> lv) - 128; // -128 : centre des texels
			const int32_t lY = (sY >> lv) - 128;
			const int32_t ix = lX >> 8, iy = lY >> 8;
			const uint32_t fx = (uint32_t)(lX & 0xFF), fy = (uint32_t)(lY & 0xFF);
			const uint32_t wx[2] = { 256 - fx, fx };
			const uint32_t wy[2] = { 256 - fy, fy };
			// Chemin rapide : les 4 texels sont opaques (cas courant d'une piste pleine).
			// La ponderation par l'alpha se simplifie : moyenne entiere, sans 64 bits par canal ni division.
			// Meme resultat que le calcul general ci-dessous, a l'arrondi pres.
			{
				const int32_t ix1 = ix + 1, iy1 = iy + 1;
				const bool inside = !largeMap || (ix >= 0 && iy >= 0 && ix1 < (int32_t)dim && iy1 < (int32_t)dim);
				if(inside) {
					const size_t r0 = (size_t)(iy & (int32_t)mask) * dim, r1 = (size_t)(iy1 & (int32_t)mask) * dim;
					const uint32_t x0 = (uint32_t)(ix & (int32_t)mask), x1 = (uint32_t)(ix1 & (int32_t)mask);
					const uint32_t c00 = px[r0 + x0], c10 = px[r0 + x1], c01 = px[r1 + x0], c11 = px[r1 + x1];
					if((c00 & c10 & c01 & c11) >= 0xFF000000u) {
						const uint32_t w00 = wx[0] * wy[0], w10 = wx[1] * wy[0], w01 = wx[0] * wy[1], w11 = wx[1] * wy[1];
						// rouge dans les bits 32+, bleu dans les bits 0+ : une multiplication pour deux canaux
						auto rb = [](uint32_t c) -> uint64_t { return ((uint64_t)(c & 0xFF0000u) << 16) | (uint64_t)(c & 0xFFu); };
						const uint64_t sRB = rb(c00) * w00 + rb(c10) * w10 + rb(c01) * w01 + rb(c11) * w11;
						const uint32_t sGi = ((c00 >> 8) & 0xFF) * w00 + ((c10 >> 8) & 0xFF) * w10 + ((c01 >> 8) & 0xFF) * w01 + ((c11 >> 8) & 0xFF) * w11;
						const uint32_t r = (uint32_t)(((sRB >> 32) + 32768) >> 16);
						const uint32_t b = (uint32_t)(((sRB & 0xFFFFFFFFull) + 32768) >> 16);
						const uint32_t g = (sGi + 32768) >> 16;
						return 0xFF000000u | (r << 16) | (g << 8) | b;
					}
				}
			}
			uint64_t sA = 0, sR = 0, sG = 0, sB = 0; // poids x alpha (somme des 4 poids = 65536)
			for(int j = 0; j < 2; j++) {
				const int32_t qy = iy + j;
				for(int i = 0; i < 2; i++) {
					const int32_t qx = ix + i;
					const uint32_t w = wx[i] * wy[j];
					if(w == 0) continue;
					uint32_t c;
					if(largeMap) {
						if(qx < 0 || qy < 0 || qx >= (int32_t)dim || qy >= (int32_t)dim) continue;
						c = px[(size_t)qy * dim + qx];
					} else {
						c = px[(size_t)(qy & (int32_t)mask) * dim + (qx & (int32_t)mask)];
					}
					const uint64_t a = (uint64_t)(c >> 24) * w;
					if(a == 0) continue;
					sA += a;
					sR += (uint64_t)((c >> 16) & 0xFF) * a;
					sG += (uint64_t)((c >> 8) & 0xFF) * a;
					sB += (uint64_t)(c & 0xFF) * a;
				}
			}
			if(sA <= 32768) return 0; // alpha moyenne <= 0.5 : pas de texel HD (comme addBilinear)
			const uint32_t a8 = (uint32_t)std::min<uint64_t>((sA + 32768) >> 16, 255);
			const double inv = 1.0 / (double)sA;
			const uint32_t r = (uint32_t)std::min(sR * inv + 0.5, 255.0);
			const uint32_t g = (uint32_t)std::min(sG * inv + 0.5, 255.0);
			const uint32_t b = (uint32_t)std::min(sB * inv + 0.5, 255.0);
			return (a8 << 24) | (r << 16) | (g << 8) | b;
		};

		// Parametres lisses a la position continue (ligne y, fraction tt dans [0,1[) :
		// pas S (8.8 texels SNES / pixel SNES), origine P, et leurs derivees par ligne SNES.
		auto evalSmooth = [&](double tt, double& Sx, double& Sy, double& Px, double& Py,
									 double& dPx, double& dPy, double& dSx, double& dSy) {
			const M7Line& A = L;
			const bool hasB = !A.FitLast && (y + 1 < cropHeight) && m7Lines[y + 1].UseFit;
			const M7Line& B = hasB ? m7Lines[y + 1] : A;
			double invA = A.Inv, invB;
			if(hasB) invB = B.Inv;
			else if(!A.FitFirst && y > 0 && m7Lines[y - 1].UseFit) invB = 2.0 * invA - m7Lines[y - 1].Inv;
			else invB = invA;
			double iv = invA + tt * (invB - invA);
			if(iv <= 1e-9) iv = invA;
			double sc = 1.0 / iv;
			double ds = -(invB - invA) * sc * sc;
			double dx = A.DirX + tt * (B.DirX - A.DirX), dy = A.DirY + tt * (B.DirY - A.DirY);
			double dn = std::sqrt(dx * dx + dy * dy); if(dn > 1e-9) { dx /= dn; dy /= dn; }
			Sx = dx * sc; Sy = dy * sc; dSx = dx * ds; dSy = dy * ds;
			double pAx = A.U[0] + A.V[0] * sc + A.W[0] * tt, pAy = A.U[1] + A.V[1] * sc + A.W[1] * tt;
			double dAx = A.V[0] * ds + A.W[0], dAy = A.V[1] * ds + A.W[1];
			if(hasB) {
				double pBx = B.U[0] + B.V[0] * sc + B.W[0] * (tt - 1.0), pBy = B.U[1] + B.V[1] * sc + B.W[1] * (tt - 1.0);
				double dBx = B.V[0] * ds + B.W[0], dBy = B.V[1] * ds + B.W[1];
				Px = (1.0 - tt) * pAx + tt * pBx; Py = (1.0 - tt) * pAy + tt * pBy;
				dPx = (1.0 - tt) * dAx + tt * dBx + (pBx - pAx);
				dPy = (1.0 - tt) * dAy + tt * dBy + (pBy - pAy);
			} else {
				Px = pAx; Py = pAy; dPx = dAx; dPy = dAy;
			}
		};

		// Derivee verticale par ligne HD (texels niveau 0, 8.8)
		const float k = (float)imgScale / (float)outScale;
		const float rawDy0X = L.Dy[0] * k, rawDy0Y = L.Dy[1] * k, rawDyGradX = L.Dy[2] * k, rawDyGradY = L.Dy[3] * k;

		int32_t startX_y = refM7Data.M7XValue - (refM7Data.M7A * (int32_t)L.RefX);
		int32_t startY_y = refM7Data.M7YValue - (refM7Data.M7C * (int32_t)L.RefX);
		int32_t startX_next = nextRefM7Data.M7XValue - (nextRefM7Data.M7A * (int32_t)L.NextRefX);
		int32_t startY_next = nextRefM7Data.M7YValue - (nextRefM7Data.M7C * (int32_t)L.NextRefX);

		for(uint32_t sy = 0; sy < outScale; sy++) {
			double t = ((double)sy + 0.5) / (double)outScale; // centre de la ligne HD

			double curM7A_d = refM7Data.M7A;
			if(refM7Data.M7A != nextRefM7Data.M7A && refM7Data.M7A > 0 && nextRefM7Data.M7A > 0) {
				double invA1 = 1.0 / (double)refM7Data.M7A;
				double invA2 = 1.0 / (double)nextRefM7Data.M7A;
				curM7A_d = 1.0 / (invA1 + t * (invA2 - invA1));
			} else {
				curM7A_d = (double)refM7Data.M7A + t * ((double)nextRefM7Data.M7A - (double)refM7Data.M7A);
			}
			double curM7C_d = refM7Data.M7C;
			if(refM7Data.M7C != nextRefM7Data.M7C && refM7Data.M7C != 0 && nextRefM7Data.M7C != 0) {
				double invC1 = 1.0 / (double)refM7Data.M7C;
				double invC2 = 1.0 / (double)nextRefM7Data.M7C;
				curM7C_d = 1.0 / (invC1 + t * (invC2 - invC1));
			} else {
				curM7C_d = (double)refM7Data.M7C + t * ((double)nextRefM7Data.M7C - (double)refM7Data.M7C);
			}

			int32_t lineStartX = startX_y + (int32_t)std::round(t * (startX_next - startX_y));
			int32_t lineStartY = startY_y + (int32_t)std::round(t * (startY_next - startY_y));
			int32_t stepX = (int32_t)std::round((curM7A_d * (double)imgScale) / (double)outScale);
			int32_t stepY = (int32_t)std::round((curM7C_d * (double)imgScale) / (double)outScale);

			uint32_t hdRowIdx = (outY * outScale + sy) * outWidth;
			int32_t exactX = lineStartX * (int32_t)imgScale + (stepX >> 1); // centre du 1er pixel HD
			int32_t exactY = lineStartY * (int32_t)imgScale + (stepY >> 1);

			float lineDy0X = rawDy0X, lineDy0Y = rawDy0Y, lineDyGradX = rawDyGradX, lineDyGradY = rawDyGradY;
			if(L.UseFit) {
				double Sx, Sy, Px, Py, dPx, dPy, dSx, dSy;
				evalSmooth(t, Sx, Sy, Px, Py, dPx, dPy, dSx, dSy);
				double hk = (double)imgScale / (double)outScale;
				stepX = (int32_t)std::lround(Sx * hk);
				stepY = (int32_t)std::lround(Sy * hk);
				// Derivee verticale par ligne HD (texels niveau 0)
				lineDy0X = (float)(dPx * hk); lineDy0Y = (float)(dPy * hk);
				lineDyGradX = (float)(dSx * hk); lineDyGradY = (float)(dSy * hk);
			}

			const float lenX = std::sqrt((float)stepX * stepX + (float)stepY * stepY) / 256.0f;

			// Accumulation precise (16.16) : un pas arrondi a 1/256 de texel derivait de ~2 texels
			// en fin de ligne, differemment a chaque ligne -> bords obliques ondules.
			int64_t posFX, posFY, stepFX, stepFY;
			{
				double stXd, stYd, p0Xd, p0Yd;
				if(L.UseFit) {
					double Sx, Sy, Px, Py, dPx, dPy, dSx, dSy;
					evalSmooth(t, Sx, Sy, Px, Py, dPx, dPy, dSx, dSy);
					double hk = (double)imgScale / (double)outScale;
					stXd = Sx * hk; stYd = Sy * hk;
					p0Xd = Px * imgScale; p0Yd = Py * imgScale;
				} else {
					stXd = (curM7A_d * (double)imgScale) / (double)outScale;
					stYd = (curM7C_d * (double)imgScale) / (double)outScale;
					p0Xd = ((double)startX_y + t * (double)(startX_next - startX_y)) * imgScale;
					p0Yd = ((double)startY_y + t * (double)(startY_next - startY_y)) * imgScale;
				}
				stepFX = (int64_t)std::llround(stXd * 256.0);
				stepFY = (int64_t)std::llround(stYd * 256.0);
				posFX = (int64_t)std::llround((p0Xd + stXd * 0.5) * 256.0);
				posFY = (int64_t)std::llround((p0Yd + stYd * 0.5) * 256.0);
			}
			exactX = (int32_t)(posFX >> 8);
			exactY = (int32_t)(posFY >> 8);

			// Colonnes hors SNES (bande 16:9) : extrapolation lineaire, on recule de wsM7 colonnes (pas par pixel HD)
			posFX -= (int64_t)wsM7 * (int64_t)outScale * stepFX;
			posFY -= (int64_t)wsM7 * (int64_t)outScale * stepFY;
			exactX = (int32_t)(posFX >> 8);
			exactY = (int32_t)(posFY >> 8);

			for(int32_t x = -wsM7; x < (int32_t)cropWidth + wsM7; x++) {
				const SdColorCache& cache = sdColorRow[x + wsM7];
				uint32_t outIdx = hdRowIdx + ((uint32_t)((int32_t)x + (int32_t)dstX) * outScale);

				// --- Niveau de detail : calcule UNE fois par pixel SNES (identique pour ses 'scale' pixels HD) ---
				float xSd = (float)x + 0.5f;
				float dyX = lineDy0X + xSd * lineDyGradX;
				float dyY = lineDy0Y + xSd * lineDyGradY;
				float lenY = std::sqrt(dyX * dyX + dyY * dyY) / 256.0f;
				float pMax = std::max(lenX, lenY);
				float pMin = std::max(std::min(lenX, lenY), 0.0001f);

				int taps = 1;
				float lambda;
				if(filterMode == Mode7FilterMode::Anisotropic) {
					taps = std::clamp((int)std::ceil(pMax / pMin), 1, kMaxAniso);
					lambda = std::log2(std::max(pMax / (float)taps, 1e-6f)) + kLodBias;
				} else {
					lambda = std::log2(std::max(pMax, 1e-6f)) + kLodBias;
				}
				if(lambda < 0.0f) lambda = 0.0f;
				int L0 = (int)lambda;
				float frac = lambda - (float)L0;
				const double tileLambdaBase = (double)lambda; // niveau de detail pour les <m7tiles> (avant ajustements)
				if(L0 >= numLevels - 1) { L0 = numLevels - 1; frac = 0.0f; }
				if(filterMode == Mode7FilterMode::BilinearLight) {
					// bilinearLight : un seul niveau (le plus proche), jamais de melange de deux niveaux
					L0 = (int)(lambda + 0.5f);
					if(L0 >= numLevels) L0 = numLevels - 1;
					frac = 0.0f;
				} else {
					// Melange de 2 niveaux seulement dans la zone de transition (economise ~40% des lectures)
					if(frac < 0.25f) frac = 0.0f;
					else if(frac > 0.75f) { L0++; frac = 0.0f; }
					else frac = (frac - 0.25f) * 2.0f;
				}

				float majX, majY;
				if(lenX >= lenY) { majX = (float)stepX; majY = (float)stepY; } else { majX = dyX; majY = dyY; }
				const float wTap = 1.0f / (float)taps;
				// niveau de detail d'une <m7tiles> : constant pour les pixels HD de ce pixel SNES tant que l'echelle de la tile ne change pas
				uint32_t ltScale = 0; int ltCached = 0;

				for(uint32_t sx = 0; sx < outScale; sx++) {
					uint32_t hdColorFromPng = 0;

					if(tilesOnly) {
						// floor=off : grosse texture non lue
					} else if(filterMode == Mode7FilterMode::Nearest) {
						int32_t lX = exactX >> L0, lY = exactY >> L0;
						int32_t ix = lX >> 8, iy = lY >> 8;
						uint32_t dim = mapDim >> L0;
						if(!(largeMap && (ix < 0 || iy < 0 || ix >= (int32_t)dim || iy >= (int32_t)dim))) {
							hdColorFromPng = levelPx[L0][(size_t)(iy & (dim - 1)) * dim + (ix & (dim - 1))];
						}
					} else if(filterMode == Mode7FilterMode::BilinearLight) {
						hdColorFromPng = sampleLight(exactX, exactY, L0);
					} else {
						float aR = 0, aG = 0, aB = 0, aA = 0;
						for(int i = 0; i < taps; i++) {
							float o = (taps == 1) ? 0.0f : (((float)i + 0.5f) / (float)taps - 0.5f);
							int32_t sX = exactX + (int32_t)(majX * o);
							int32_t sY = exactY + (int32_t)(majY * o);
							if(frac == 0.0f) {
								addBilinear(sX, sY, L0, wTap, aR, aG, aB, aA);
							} else {
								addBilinear(sX, sY, L0, wTap * (1.0f - frac), aR, aG, aB, aA);
								addBilinear(sX, sY, L0 + 1, wTap * frac, aR, aG, aB, aA);
							}
						}
						if(aA > 0.5f) {
							float inv = 1.0f / aA;
							uint32_t a = (uint32_t)std::min(aA + 0.5f, 255.0f);
							uint32_t r = (uint32_t)std::min(aR * inv + 0.5f, 255.0f);
							uint32_t g = (uint32_t)std::min(aG * inv + 0.5f, 255.0f);
							uint32_t b = (uint32_t)std::min(aB * inv + 0.5f, 255.0f);
							hdColorFromPng = (a << 24) | (r << 16) | (g << 8) | b;
						}
					}

					// --- Tile Mode 7 individuelle presente dans cette case de la carte ? ---
					if(anyM7Cell) {
						const int64_t W16 = (int64_t)1024 << 16;
						int64_t mX, mY; // coordonnee carte, 16.16 texels SNES
						if(imgShift >= 0) { mX = posFX >> imgShift; mY = posFY >> imgShift; }
						else { mX = posFX / (int64_t)imgScale; mY = posFY / (int64_t)imgScale; }
						SnesHdMode7Image* timg = nullptr;
						int64_t lx16, ly16; // position dans la case (16.16 texels SNES, 0..8)
						bool outside = (mX < 0 || mY < 0 || mX >= W16 || mY >= W16);
						if(outside && largeMap) {
							timg = m7OutsideTile;
							const int64_t C16 = (int64_t)8 << 16;
							lx16 = mX & (C16 - 1); ly16 = mY & (C16 - 1); // C16 puissance de 2 : modulo positif = masque
						} else {
							int64_t wx = mX & (W16 - 1), wy = mY & (W16 - 1); // W16 puissance de 2 : modulo positif = masque
							int64_t cx = wx >> 19, cy = wy >> 19;
							timg = m7CellTile[(size_t)cy * 128 + (size_t)cx];
							lx16 = wx - (cx << 19); ly16 = wy - (cy << 19);
						}
						if(timg) {
							const uint32_t tScale = timg->Scale;
							const int tLevels = (int)timg->TileMips.size();
							if(tScale != ltScale) {
								if(tScale != tLogScale) { tLogScale = tScale; tLog = std::log2((double)tScale / (double)imgScale); }
								ltScale = tScale;
								ltCached = (int)std::lround(tileLambdaBase + tLog);
							}
							int lt = ltCached;
							lt = std::clamp(lt, 0, tLevels - 1);
							const uint32_t dim = (8 * tScale) >> lt;
							const uint32_t* tp = timg->TileMips[lt].data();
							// 8.8 texels de la tile au niveau lt, centre des texels
							int32_t tx = (int32_t)((lx16 * (int64_t)tScale) >> (8 + lt)) - 128;
							int32_t ty = (int32_t)((ly16 * (int64_t)tScale) >> (8 + lt)) - 128;
							int32_t ix = tx >> 8, iy = ty >> 8;
							float fx = (tx & 0xFF) * (1.0f / 256.0f), fy = (ty & 0xFF) * (1.0f / 256.0f);
							float tA = 0, tR = 0, tG = 0, tB = 0;
							const float wq[4] = { (1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy };
							const int32_t qx[4] = { ix, ix + 1, ix, ix + 1 };
							const int32_t qy[4] = { iy, iy, iy + 1, iy + 1 };
							for(int q = 0; q < 4; q++) {
								int32_t cxq = std::clamp(qx[q], 0, (int32_t)dim - 1), cyq = std::clamp(qy[q], 0, (int32_t)dim - 1);
								uint32_t c = tp[(size_t)cyq * dim + cxq];
								float a = (float)(c >> 24) * wq[q];
								tA += a; tR += ((c >> 16) & 0xFF) * a; tG += ((c >> 8) & 0xFF) * a; tB += (c & 0xFF) * a;
							}
							if(tA > 0.5f) {
								// Tile par-dessus la piste (alpha de la tile)
								float ta = std::min(tA, 255.0f) / 255.0f;
								float r = tR / tA, g = tG / tA, b = tB / tA;
								float ma = (float)(hdColorFromPng >> 24) / 255.0f;
								float mr = (float)((hdColorFromPng >> 16) & 0xFF), mg = (float)((hdColorFromPng >> 8) & 0xFF), mb = (float)(hdColorFromPng & 0xFF);
								float oa = ta + ma * (1.0f - ta);
								if(oa > 0.0f) {
									float k1 = ta / oa, k2 = ma * (1.0f - ta) / oa;
									uint32_t orr = (uint32_t)std::min(r * k1 + mr * k2 + 0.5f, 255.0f);
									uint32_t og = (uint32_t)std::min(g * k1 + mg * k2 + 0.5f, 255.0f);
									uint32_t ob = (uint32_t)std::min(b * k1 + mb * k2 + 0.5f, 255.0f);
									uint32_t oA = (uint32_t)std::min(oa * 255.0f + 0.5f, 255.0f);
									hdColorFromPng = (oA << 24) | (orr << 16) | (og << 8) | ob;
								}
							}
						}
					}

					// <m7material> : cartes PBR au meme point de la carte (normale, rugosite, metal, AO, emissive, couleur)
					if(matOn && !tilesOnly && (hdColorFromPng >> 24) > 0) {
						const double mu = (double)posFX / ((double)imgScale * 65536.0), mv = (double)posFY / ((double)imgScale * 65536.0);
						const SnesHdM7MaterialInfo* M = nullptr;
						if(!cellMat.empty()) {
							int cx = (int)std::floor(mu / 8.0), cy = (int)std::floor(mv / 8.0);
							if(!largeMap) { cx &= 127; cy &= 127; }
							if(cx >= 0 && cy >= 0 && cx < 128 && cy < 128) M = cellMat[(size_t)cy * 128 + cx];
						}
						if(!M) M = lineMat[y];
						// au loin, une repetition du materiau ne couvre que quelques pixels HD : relief invisible.
						// Fondu de 8 a 3 pixels par repetition, puis plus aucune lecture (sauf couleur / emission a garder)
						float matK = 1.0f;
						if(M) {
							const float scl0 = M->Scale > 0 ? M->Scale : (M->OnImg ? 64.0f : 8.0f);
							const float repPx = (float)imgScale * scl0 / std::max(1e-6f, pMax); // pixels HD par repetition
							matK = std::clamp((repPx - 3.0f) * 0.2f, 0.0f, 1.0f);
							if(matK <= 0.0f && !(M->ColorMode && M->Albedo.Valid()) && !M->Emissive.Valid()) M = nullptr;
						}
						if(M) {
							const float scl = M->Scale > 0 ? M->Scale : (M->OnImg ? 64.0f : 8.0f);
							const float fu = (float)(mu / scl), fv = (float)(mv / scl);
							const float texPerHd = pMax / (float)imgScale / scl; // repetitions par pixel HD
							float smp[4];
							float cr = (float)((hdColorFromPng >> 16) & 0xFF), cg = (float)((hdColorFromPng >> 8) & 0xFF), cb = (float)(hdColorFromPng & 0xFF);
							if(M->ColorMode && M->Albedo.Valid()) {
								M->Albedo.Sample(fu, fv, texPerHd * M->Albedo.W[0], smp);
								const float k = M->ColorMode == 1 ? 1.0f : M->Mix;
								cr += (smp[1] * 255.0f - cr) * k; cg += (smp[2] * 255.0f - cg) * k; cb += (smp[3] * 255.0f - cb) * k;
							}
							// une seule lecture pour normale + rugosite + AO (image regroupee au chargement)
							float ao = 1.0f, rough = M->RoughValue, metal = M->MetalValue, pnR = 0.5f, pnG = 0.5f;
							if(M->Packed.Valid() && matK > 0.0f) { M->Packed.Sample(fu, fv, texPerHd * M->Packed.W[0], smp); ao = smp[0]; pnR = smp[1]; pnG = smp[2]; rough = smp[3]; }
							if(M->Metal.Valid() && matK > 0.0f) { M->Metal.Sample(fu, fv, texPerHd * M->Metal.W[0], smp); metal = smp[1]; }
							const float aoK = 1.0f - (1.0f - ao) * M->AoStrength * matK;
							cr *= aoK; cg *= aoK; cb *= aoK;
							hdColorFromPng = (hdColorFromPng & 0xFF000000) | ((uint32_t)std::clamp(cr + 0.5f, 0.0f, 255.0f) << 16) | ((uint32_t)std::clamp(cg + 0.5f, 0.0f, 255.0f) << 8) | (uint32_t)std::clamp(cb + 0.5f, 0.0f, 255.0f);
							float nx = 0, ny = 0;
							if(M->HasNormal) {
								// espace de la texture -> carte : x -> +u, vert (haut de l'image en GL) -> -v ; z recalcule
								nx = (pnR * 2.0f - 1.0f);
								ny = (pnG * 2.0f - 1.0f) * (M->NormalDX ? 1.0f : -1.0f);
								const float nz = std::sqrt(std::max(0.0025f, 1.0f - nx * nx - ny * ny));
								nx *= M->Strength * matK; ny *= M->Strength * matK;
								const float il = 1.0f / std::sqrt(nx * nx + ny * ny + nz * nz);
								nx *= il; ny *= il;
							}
							const size_t pi = outIdx + sx;
							if(M->Debug == 1) { // debug=normal : normale en couleur (plat = bleu-violet 128,128,255)
								const float nz = std::sqrt(std::max(0.0f, 1.0f - nx * nx - ny * ny));
								hdColorFromPng = 0xFF000000 | ((uint32_t)((nx * 0.5f + 0.5f) * 255) << 16) | ((uint32_t)((-ny * 0.5f + 0.5f) * 255) << 8) | (uint32_t)((nz * 0.5f + 0.5f) * 255);
							}
							s_matN[pi] = (uint16_t)((uint8_t)(int8_t)std::lround(nx * 127.0f) | ((uint16_t)(uint8_t)(int8_t)std::lround(ny * 127.0f) << 8));
							s_matRM[pi] = (uint32_t)(rough * 255.0f + 0.5f) | ((uint32_t)(metal * 255.0f + 0.5f) << 8) | ((uint32_t)std::min(255.0f, M->Specular * 64.0f * matK) << 16);
							s_matZ[pi] = pixelZ;
							s_matRow[pi / outWidth] = 1;
							if(matEmisOn) {
								uint32_t em = 0;
								if(M->Emissive.Valid()) {
									M->Emissive.Sample(fu, fv, texPerHd * M->Emissive.W[0], smp);
									const float e = M->EmissiveStrength * 255.0f;
									em = ((uint32_t)std::min(255.0f, smp[1] * e) << 16) | ((uint32_t)std::min(255.0f, smp[2] * e) << 8) | (uint32_t)std::min(255.0f, smp[3] * e);
								}
								s_matEm[pi] = em;
							}
						}
					}

					// <m7LiquidBackground> : liquide visible a travers les pixels (semi-)transparents de la texture
					if(lineLiq && !tilesOnly && (hdColorFromPng >> 24) < 255) {
						const double lu = (double)posFX / ((double)imgScale * 65536.0), lv = (double)posFY / ((double)imgScale * 65536.0);
						const float ta = (float)(hdColorFromPng >> 24) / 255.0f;
						const uint32_t wc = liquidShade(*lineLiq, lu, lv, pMax / (float)imgScale, lineZn, ta);
						const float ia = 1.0f - ta;
						const uint32_t lr = (uint32_t)(((wc >> 16) & 0xFF) * ia + ((hdColorFromPng >> 16) & 0xFF) * ta + 0.5f);
						const uint32_t lg = (uint32_t)(((wc >> 8) & 0xFF) * ia + ((hdColorFromPng >> 8) & 0xFF) * ta + 0.5f);
						const uint32_t lb = (uint32_t)((wc & 0xFF) * ia + (hdColorFromPng & 0xFF) * ta + 0.5f);
						hdColorFromPng = 0xFF000000 | (std::min(lr, 255u) << 16) | (std::min(lg, 255u) << 8) | std::min(lb, 255u);
						if(lineLiq->ObjReflect > 0) s_liqCov[outIdx + sx] = (uint16_t)(((uint32_t)pixelZ << 8) | (uint32_t)std::clamp(ia * 255.0f + 0.5f, 0.0f, 255.0f));
					}

					uint32_t finalColor;
					if((hdColorFromPng >> 24) > 0) {
						if(applyColorMath) {
							int outR = std::clamp(((int)(hdColorFromPng >> 16) & 0xFF) + cache.diffR, 0, 255);
							int outG = std::clamp(((int)(hdColorFromPng >> 8) & 0xFF) + cache.diffG, 0, 255);
							int outB = std::clamp(((int)hdColorFromPng & 0xFF) + cache.diffB, 0, 255);
							finalColor = (hdColorFromPng & 0xFF000000) | (outR << 16) | (outG << 8) | outB;
						} else {
							finalColor = hdColorFromPng | 0xFF000000;
						}
					} else {
						finalColor = 0x00000000;
					}

					if(tilesOnly) {
						// alpha de la tile garde (bords anticreneles), pose sur le sol apres le monde 3D (composeBand)
						s_m7TileCol[outIdx + sx] = ((hdColorFromPng >> 24) == 0) ? 0u : ((finalColor & 0x00FFFFFFu) | (hdColorFromPng & 0xFF000000u));
					} else {
						const bool wsBand = (x < 0 || x >= (int32_t)cropWidth); // colonne de bande 16:9 (hors SNES)
						if(wsBand && (finalColor >> 24) == 0) {
							out[outIdx + sx] = 0xFF000000; // bande hors carte : noir opaque, sans Z
							_zBuffer[outIdx + sx] = 0;
						} else {
							out[outIdx + sx] = finalColor;
							_zBuffer[outIdx + sx] = ((finalColor >> 24) == 0) ? 0 : pixelZ;
						}
						if(ign2dOn) s_ign2D[outIdx + sx] = m7LineIgn ? 1 : 0;
					}

					posFX += stepFX;
					posFY += stepFY;
					exactX = (int32_t)(posFX >> 8);
					exactY = (int32_t)(posFY >> 8);
				}
			}
		}
	};

	// <m7world> floor=off (tiles gardees) : les <m7tiles> sont rendues par pixel HD comme la carte Mode 7 (au lieu d'un dessin par pixel SNES
	// tres crenele), dans s_m7TileCol, puis posees sur le sol apres le monde 3D
	if(m7TileMarks && anyM7Cell && s_m7TileCol.size() == (size_t)outWidth * hdHeight) {
		m7TileLine.assign(cropHeight, 0);
		for(uint32_t y = 0; y < cropHeight && y < m7FloorOff.size(); y++) {
			if(m7FloorOff[y] == 1 && m7Lines[y].Img) m7TileLine[y] = 1;
		}
	}
	_prepBeforeMs += msSince(tPrep0);
	if(anyMode7) {
		SnesHdPassTimer tmPass(_passMs[0]);
		// Lignes reparties sur plusieurs coeurs (entrelacees pour equilibrer la charge).
		// On laisse 2 coeurs a l'emulation et au reste du systeme.
		int nThreads = _pool.Size();
		if(nThreads <= 1 || cropHeight < 16) {
			for(uint32_t y = 0; y < cropHeight; y++) {
				if(m7Lines[y].Img) { if(m7FloorOff.empty() || !m7FloorOff[y]) renderMode7Line(y, false); else if(!m7TileLine.empty() && m7TileLine[y]) renderMode7Line(y, true); }
			}
		} else {
			_pool.Run(nThreads, [&](int t) {
				for(uint32_t y = (uint32_t)t; y < cropHeight; y += (uint32_t)nThreads) {
					if(m7Lines[y].Img) { if(m7FloorOff.empty() || !m7FloorOff[y]) renderMode7Line(y, false); else if(!m7TileLine.empty() && m7TileLine[y]) renderMode7Line(y, true); }
				}
			});
		}
	}

			auto renderMode7Tile = [&](const SnesHdPixelData& m7Data, uint8_t targetZ, bool useColorMath, uint32_t outX, uint32_t outY, uint32_t sdColor) {
				SnesHdMode7Image* m7Img = _framePack->GetMode7Image(m7Data.M7TileHash);
				const bool m7TileIgn = ign2dOn && m7Img && m7Img->IsIgnored2D(); // <Ignore2DOverlays> : tile m7tiles entiere

				if(m7Img && m7Img->Bitmap && !m7Img->Bitmap->PixelData.empty()) {
					const uint32_t* rawPixelData = m7Img->Bitmap->PixelData.data();

					uint32_t imgScale = m7Img->Scale;
					int32_t tileDim = 8 * imgScale;

					uint32_t pngWidth = m7Img->Bitmap->Width;
					uint32_t pngHeight = m7Img->Bitmap->Height;
					int32_t atlasSrcX = m7Img->X;
					int32_t atlasSrcY = m7Img->Y;

					uint32_t mapDim = 1024 * imgScale;
					uint32_t bitMask = mapDim - 1;

					uint32_t baseSdColor = _calculatedPalette[m7Data.BaseColor];
					int diffR = 0, diffG = 0, diffB = 0;
					if(useColorMath) {
						diffR = ((sdColor >> 16) & 0xFF) - ((baseSdColor >> 16) & 0xFF);
						diffG = ((sdColor >> 8) & 0xFF) - ((baseSdColor >> 8) & 0xFF);
						diffB = (sdColor & 0xFF) - (baseSdColor & 0xFF);
					}

					int32_t baseHD_X = m7Data.M7XValue * imgScale;
					int32_t baseHD_Y = m7Data.M7YValue * imgScale;

					int32_t snesM7X = (m7Data.M7XValue >> 8) & 1023;
					int32_t snesM7Y = (m7Data.M7YValue >> 8) & 1023;
					int32_t tileMinX = (snesM7X & ~7) * imgScale;
					int32_t tileMinY = (snesM7Y & ~7) * imgScale;

					int32_t stepX = (m7Data.M7A * (int32_t)imgScale) / (int32_t)scale;
					int32_t stepY = (m7Data.M7C * (int32_t)imgScale) / (int32_t)scale;
					int32_t stepYTermX = (m7Data.M7B * (int32_t)imgScale) / (int32_t)scale;
					int32_t stepYTermY = (m7Data.M7D * (int32_t)imgScale) / (int32_t)scale;

					double lenX = std::sqrt((double)stepX * stepX + (double)stepY * stepY) / 256.0;
					double lenY = std::sqrt((double)stepYTermX * stepYTermX + (double)stepYTermY * stepYTermY) / 256.0;

					double maxLen = std::max(lenX, lenY);
					double minLen = std::max(std::min(lenX, lenY), 0.001);

					int tileSamples = std::clamp((int)std::ceil(maxLen / minLen), 1, 16);

					double dirU = (lenX >= lenY && lenX > 0.0001) ? (stepX / (lenX * 256.0)) : (lenY > 0.0001 ? (stepYTermX / (lenY * 256.0)) : 1.0);
					double dirV = (lenX >= lenY && lenX > 0.0001) ? (stepY / (lenX * 256.0)) : (lenY > 0.0001 ? (stepYTermY / (lenY * 256.0)) : 0.0);

					auto getTileTexel = [&](int32_t sampleX, int32_t sampleY) -> uint32_t {
						int32_t px = sampleX >> 8;
						int32_t py = sampleY >> 8;
						int32_t localX = (px - tileMinX) & bitMask;
						int32_t localY = (py - tileMinY) & bitMask;

						if(localX > (int32_t)(bitMask >> 1)) localX = 0;
						else if(localX >= tileDim) localX = tileDim - 1;

						if(localY > (int32_t)(bitMask >> 1)) localY = 0;
						else if(localY >= tileDim) localY = tileDim - 1;

						uint32_t finalReadX = atlasSrcX + localX;
						uint32_t finalReadY = atlasSrcY + localY;

						if(finalReadX < pngWidth && finalReadY < pngHeight) {
							return rawPixelData[finalReadY * pngWidth + finalReadX];
						}
						return 0;
					};

					auto sampleTileBilinear = [&](int32_t sampleX, int32_t sampleY) -> uint32_t {
						uint32_t fracX = sampleX & 0xFF;
						uint32_t fracY = sampleY & 0xFF;

						uint32_t p00 = getTileTexel(sampleX, sampleY);
						uint32_t p10 = getTileTexel(sampleX + 256, sampleY);
						uint32_t p01 = getTileTexel(sampleX, sampleY + 256);
						uint32_t p11 = getTileTexel(sampleX + 256, sampleY + 256);

						uint32_t w00 = ((256 - fracX) * (256 - fracY)) >> 8;
						uint32_t w10 = (fracX * (256 - fracY)) >> 8;
						uint32_t w01 = ((256 - fracX) * fracY) >> 8;
						uint32_t w11 = (fracX * fracY) >> 8;

						uint32_t a = (((p00 >> 24) & 0xFF) * w00 + ((p10 >> 24) & 0xFF) * w10 + ((p01 >> 24) & 0xFF) * w01 + ((p11 >> 24) & 0xFF) * w11) >> 8;
						if(a == 0) return 0;

						uint32_t r = (((p00 >> 16) & 0xFF) * w00 + ((p10 >> 16) & 0xFF) * w10 + ((p01 >> 16) & 0xFF) * w01 + ((p11 >> 16) & 0xFF) * w11) >> 8;
						uint32_t g = (((p00 >> 8) & 0xFF) * w00 + ((p10 >> 8) & 0xFF) * w10 + ((p01 >> 8) & 0xFF) * w01 + ((p11 >> 8) & 0xFF) * w11) >> 8;
						uint32_t b = ((p00 & 0xFF) * w00 + (p10 & 0xFF) * w10 + (p01 & 0xFF) * w01 + (p11 & 0xFF) * w11) >> 8;

						return (a << 24) | (r << 16) | (g << 8) | b;
					};

					for(uint32_t sy = 0; sy < scale; sy++) {
						int32_t yTermX = stepYTermX * (int32_t)sy;
						int32_t yTermY = stepYTermY * (int32_t)sy;
						uint32_t outBaseIdx = (outY * scale + sy) * outWidth + (outX * scale);

						for(uint32_t sx = 0; sx < scale; sx++) {
							int32_t exactX = baseHD_X + stepX * (int32_t)sx + yTermX;
							int32_t exactY = baseHD_Y + stepY * (int32_t)sx + yTermY;

							uint32_t hdColorFromPng = 0;

							if(m7Img->FilterMode == Mode7FilterMode::Anisotropic) {
								uint32_t sumR = 0, sumG = 0, sumB = 0, sumA = 0;
								double stepSize = maxLen / tileSamples;
								double startOffset = -0.5 * maxLen + 0.5 * stepSize;

								for(int i = 0; i < tileSamples; i++) {
									double offset = startOffset + i * stepSize;
									int32_t sampleX = exactX + (int32_t)(offset * dirU * 256.0);
									int32_t sampleY = exactY + (int32_t)(offset * dirV * 256.0);

									uint32_t c = sampleTileBilinear(sampleX, sampleY);
									uint32_t a = (c >> 24) & 0xFF;
									sumA += a;
									sumR += ((c >> 16) & 0xFF) * a;
									sumG += ((c >> 8) & 0xFF) * a;
									sumB += (c & 0xFF) * a;
								}

								if(sumA > 0) {
									uint32_t avgA = sumA / tileSamples;
									uint32_t avgR = sumR / sumA;
									uint32_t avgG = sumG / sumA;
									uint32_t avgB = sumB / sumA;
									hdColorFromPng = (avgA << 24) | (avgR << 16) | (avgG << 8) | avgB;
								}
							} else if(m7Img->FilterMode == Mode7FilterMode::Bilinear || m7Img->FilterMode == Mode7FilterMode::BilinearLight) {
								hdColorFromPng = sampleTileBilinear(exactX, exactY);
							} else {
								hdColorFromPng = getTileTexel(exactX, exactY);
							}

							if((hdColorFromPng >> 24) > 0) {
								int outR = ((hdColorFromPng >> 16) & 0xFF) + diffR;
								int outG = ((hdColorFromPng >> 8) & 0xFF) + diffG;
								int outB = (hdColorFromPng & 0xFF) + diffB;

								outR = std::clamp(outR, 0, 255);
								outG = std::clamp(outG, 0, 255);
								outB = std::clamp(outB, 0, 255);

								uint32_t finalColor = (hdColorFromPng & 0xFF000000) | (outR << 16) | (outG << 8) | outB;

								out[outBaseIdx + sx] = finalColor;
								if(ign2dOn) s_ign2D[outBaseIdx + sx] = m7TileIgn ? 1 : 0;
								_zBuffer[outBaseIdx + sx] = targetZ;
							}
						}
					}
				}
			};

	// --- ETAPE 2 16:9 : BANDES MODE 7 (<m7tiles>) ---
	// Colonnes de bande (SD) : [0, wsExt) et [sdTotal - wsExt, sdTotal). Donnees : hdBuffer si la colonne SNES
	// est dans 0..255, sinon la rangee de bande calculee par la PPU (SnesHdM7BandBase).
	if(wsExt > 0) {
		const uint32_t sdTotal = outWidth / scale;
		for(uint32_t y = 0; y < cropHeight; y++) {
			if(m7Lines[y].Img) continue; // lignes deja rendues par la passe m7img
			const uint32_t snesYb = y + srcY;
			const uint32_t outYb = y + dstY;
			for(uint32_t bi = 0; bi < 2 * wsExt; bi++) {
				const uint32_t outXb = (bi < wsExt) ? bi : (sdTotal - 2 * wsExt + bi);
				const int32_t snesXb = (int32_t)outXb - (int32_t)dstX + (int32_t)srcX;
				const SnesHdPixelData* px = nullptr;
				if(snesXb >= 0 && snesXb < 256) px = &hdBuffer[snesYb * _baseFrameInfo.Width + snesXb];
				else if(snesXb >= -128 && snesXb < 0) px = &hdBuffer[SnesHdM7BandBase + snesYb * 256 + (snesXb + 128)];
				else if(snesXb >= 256 && snesXb < 384) px = &hdBuffer[SnesHdM7BandBase + snesYb * 256 + (snesXb - 128)];
				if(!px || !px->IsMode7Tile) continue;
				uint8_t bandZ = (uint8_t)(20 + px->SnesPriorityLevel * 4);
				if(px->IsHighPriority) bandZ += 2;
				renderMode7Tile(*px, bandZ, false, outXb, outYb, 0u);
			}
		}
	}

	const auto tPrep1 = std::chrono::steady_clock::now();
	// <setTexture> : regle active de chaque case (premiere regle vraie de la case, conditions evaluees une fois par image)
	std::vector<const SnesHdSetTextureInfo*> setTexRule;
	if(_framePack && !_framePack->SetTextureSlots.empty()) {
		std::vector<int8_t> ruleOn(_framePack->SetTextures.size(), -1);
		setTexRule.assign(_framePack->SetTextureSlots.size(), nullptr);
		for(size_t si = 0; si < _framePack->SetTextureSlots.size(); si++) {
			for(int ri : _framePack->SetTextureSlots[si]) {
				if(ri < 0 || (size_t)ri >= ruleOn.size()) continue;
				SnesHdSetTextureInfo& r = *_framePack->SetTextures[(size_t)ri];
				if(ruleOn[(size_t)ri] < 0) {
					bool on = r.Texture != nullptr;
					if(on) { r.Texture->Init(); on = r.Texture->Width > 0 && r.Texture->Height >= (uint32_t)r.Frames && r.Texture->PixelData.size() >= (size_t)r.Texture->Width * r.Texture->Height; }
					if(on) { // cartes du materiau : une carte vide (PNG illisible) est retiree
						SnesHdPackBitmapInfo** maps[3] = { &r.NormalTex, &r.RoughTex, &r.AoTex };
						for(SnesHdPackBitmapInfo** m : maps) { if(*m) { if((*m)->Width == 0 || (*m)->Height == 0 || (*m)->PixelData.size() < (size_t)(*m)->Width * (*m)->Height) *m = nullptr; } } // decodees au chargement
						if(!r.LutOk) r.BuildLuts(); // tables de conversion du materiau (une fois)
					}
					ruleOn[(size_t)ri] = (on && r.MatchesCondition()) ? 1 : 0;
				}
				if(ruleOn[(size_t)ri] == 1) { setTexRule[si] = &r; break; }
			}
		}
	}
	const uint32_t setTexFrame = _framePack ? _framePack->ScreenInfo.FrameNumber : 0u;
	auto setTexColor = [&](const SnesHdSetTextureInfo& r, uint32_t wx, uint32_t wy, uint32_t sx, uint32_t sy) -> uint32_t {
		return SnesHdSetTexSample(r, wx, wy, sx, sy, scale, setTexFrame);
	};
	for(uint32_t y = 0; y < cropHeight; y++) {
		uint32_t snesY = y + srcY;
		uint32_t outY = y + dstY;

		// --- BOUCLE X POUR LES SPRITES ET TUILES DE BASE ---
		for(uint32_t x = 0; x < cropWidth; x++) {
			uint32_t snesX = x + srcX;
			uint32_t outX = x + dstX;

			uint32_t bufferOffset = snesY * _baseFrameInfo.Width + snesX;
			uint16_t snesPixel = cwPixel(snesY, snesX, ppuOutputBuffer[bufferOffset]);

			SnesHdPixelData hdDataMain = hdBuffer[bufferOffset];
			SnesHdPixelData hdDataSub = hdSubBuffer[bufferOffset];
			SnesHdPixelData hdData = hdDataMain;

			bool hasSubScreenHdElement = (hdDataSub.Tile != nullptr && !hdDataSub.Tile->HdTileData.empty());
			if(hasSubScreenHdElement) {
				hdData = hdDataSub;
			}

			// <m7world> floor=off : sous un sprite, pas de <m7tiles> HD posee par-dessus (le sprite est devant le sol)
			if(hdData.IsSprite && !m7TileLine.empty() && m7TileLine[y]) {
				for(uint32_t sy2 = 0; sy2 < scale; sy2++) {
					uint32_t* rowT = &s_m7TileCol[(size_t)(outY * scale + sy2) * outWidth + (size_t)outX * scale];
					for(uint32_t sx2 = 0; sx2 < scale; sx2++) rowT[sx2] = 0u;
				}
			}
			// <m7world> floor=off : pixel du sol Mode 7 (tout ce qui n'est pas un sprite sur une ligne de sol) -> couleur unie, Z 0
			if(!m7FloorOff.empty() && m7FloorOff[y] && !hdData.IsSprite) {
				const uint32_t fc = 0xFF000000u | m7FloorColor;
				for(uint32_t sy2 = 0; sy2 < scale; sy2++) {
					uint32_t* rowO = out + (size_t)(outY * scale + sy2) * outWidth + (size_t)outX * scale;
					for(uint32_t sx2 = 0; sx2 < scale; sx2++) rowO[sx2] = fc;
				}
				// m7tiles gardees (floor=off seul) : la tile est dessinee sur la couleur, et ses pixels opaques sont notes comme poses au sol
				// (le monde 3D ne les recouvre que s'il est plus proche : un mur devant une piece la cache, la piste non)
				if(m7FloorOff[y] == 1 && !m7TileLine.empty() && m7TileLine[y]) {
					// tiles deja rendues en HD (s_m7TileCol) : leur coeur opaque est note comme pose au sol (le monde 3D ne le dessine pas),
					// les bords semi-transparents sont poses apres le monde 3D, par-dessus sa piste (composeBand)
					if(m7TileMarks) {
						for(uint32_t sy2 = 0; sy2 < scale; sy2++) {
							const size_t base = (size_t)(outY * scale + sy2) * outWidth + (size_t)outX * scale;
							for(uint32_t sx2 = 0; sx2 < scale; sx2++) {
								if((s_m7TileCol[base + sx2] >> 24) >= 250) s_m7TileMask[base + sx2] = 1;
							}
						}
					}
				} else if(m7FloorOff[y] == 1 && hdData.IsMode7Tile) {
					uint8_t tz = (uint8_t)(20 + hdData.SnesPriorityLevel * 4);
					if(hdData.IsHighPriority) tz += 2;
					renderMode7Tile(hdData, tz, false, outX, outY, 0u);
					if(m7TileMarks) {
						for(uint32_t sy2 = 0; sy2 < scale; sy2++) {
							const size_t base = (size_t)(outY * scale + sy2) * outWidth + (size_t)outX * scale;
							for(uint32_t sx2 = 0; sx2 < scale; sx2++) {
								if(_zBuffer[base + sx2] == tz && (out[base + sx2] >> 24) >= 128) s_m7TileMask[base + sx2] = 1;
							}
						}
					}
				}
				continue;
			}
			if(hdData.IsMode7) continue;

			uint32_t sdColor = _framePack->IsColorMathDisabled
				? _calculatedPalette[hdData.BaseColor]
				: _calculatedPalette[snesPixel];

			uint8_t pixelZ = 20 + (hdData.SnesPriorityLevel * 4);
			if(hdData.IsHighPriority) pixelZ += 2;

			if(!hdData.IsSprite && hdData.SourceLayer >= 0 && hdData.SourceLayer < 4) {
				for(auto& rule : _framePack->LayerOrders) {
					if(!rule.MatchesCondition(snesX, snesY, &hdData)) continue;
					pixelZ = rule.ZIndexBg[hdData.SourceLayer];
					if(hdData.IsHighPriority) pixelZ += 2;
					break;
				}
			}

			// --- STEP 1.5: INDIVIDUAL MODE 7 TILES (<m7tiles>) WITH ANISOTROPIC FILTERING ---

			// Si une tuile Mode 7 individuelle (<m7tiles>) se trouve sous le sprite (sauvegardée dans hdDataSub),
			// on la dessine d'abord dans le buffer de sortie afin que le fond ne reste pas noir/transparent sous le sprite.
			// Lignes rendues par la passe Mode 7 HD : les <m7tiles> y sont deja echantillonnees
			// a la resolution HD. Le rendu bloc par bloc ne sert plus qu'aux autres lignes.
			const bool m7LineDone = (m7Lines[y].Img != nullptr);
			if(hdDataSub.IsMode7Tile && !m7LineDone) {
				uint8_t m7PixelZ = 20 + (hdDataSub.SnesPriorityLevel * 4);
				renderMode7Tile(hdDataSub, m7PixelZ, false, outX, outY, sdColor);
			}

			if(hdData.IsMode7Tile) {
				if(!m7LineDone) renderMode7Tile(hdData, pixelZ, true, outX, outY, sdColor);
				continue;
			}

			// <setTexture> : tile de BG listee, regle vraie : la texture remplace son dessin (SD ou HD)
			const SnesHdSetTextureInfo* setTex = (!hdData.IsSprite && hdData.TexSlot && hdData.TexSlot <= setTexRule.size()) ? setTexRule[hdData.TexSlot - 1] : nullptr;
			uint16_t setTexWX = hdData.WorldX, setTexWY = hdData.WorldY;
			// fond a l'ecran principal (aucune source dessinee : priorite 0) et BG liste sur l'ecran secondaire, montre par le color math
			// (Zelda 3 : etage du bas des donjons, BG1 sur l'ecran secondaire seulement) : texture de ce BG
			if(!setTex && !setTexRule.empty() && !hdDataMain.IsSprite && hdDataMain.Tile == nullptr && hdDataMain.SnesPriorityLevel == 0 && hdDataMain.TexSlot == 0 &&
			   !hdDataSub.IsSprite && hdDataSub.TexSlot && hdDataSub.TexSlot <= setTexRule.size() && setTexRule[hdDataSub.TexSlot - 1]) {
				setTex = setTexRule[hdDataSub.TexSlot - 1];
				setTexWX = hdDataSub.WorldX; setTexWY = hdDataSub.WorldY;
			}

			// CAPTURE DES TUILES DE BASE (Sprites et Backgrounds)
			if(!setTex && hdData.Tile != nullptr && !hdData.Tile->HdTileData.empty()) {
				int visualX = hdData.IsSprite
					? (hdData.HFlip ? (7 - hdData.TileX) : hdData.TileX)
					: (hdData.HFlip ? hdData.TileX : (7 - hdData.TileX));

				int visualY = hdData.VFlip ? (7 - hdData.TileY) : hdData.TileY;

				int startX = (int)outX - visualX;
				int startY = (int)outY - visualY;

				bool alreadyCaptured = false;
				for(int i = (int)tilesToExpand.size() - 1; i >= 0; i--) {
					if(tilesToExpand[i].Tile == hdData.Tile &&
					   tilesToExpand[i].startX == startX &&
					   tilesToExpand[i].startY == startY &&
					   tilesToExpand[i].oamIndex == hdData.OamIndex) {
						alreadyCaptured = true;
						break;
					}
				}

				if(!alreadyCaptured) {
					tilesToExpand.push_back({ hdData.Tile, startX, startY, pixelZ,
											  hdData.HFlip, hdData.VFlip, hdData.BaseColor, hdData.OamIndex });
				}
			}

			// CAPTURE DES SPRITES EN SECOND PLAN (CHEVAUCHEMENT / SPRITES PERDANTS)
			if(hdBehindBuffer != nullptr) {
				SnesHdPixelData hdBehindData = hdBehindBuffer[bufferOffset];
				if(hdBehindData.Tile != nullptr && !hdBehindData.Tile->HdTileData.empty() &&
				   !(anySprHide && hdBehindData.OamIndex < 128 && sprHide[hdBehindData.OamIndex])) {
					int visualX = hdBehindData.HFlip ? (7 - hdBehindData.TileX) : hdBehindData.TileX;
					int visualY = hdBehindData.VFlip ? (7 - hdBehindData.TileY) : hdBehindData.TileY;

					int startX = (int)outX - visualX;
					int startY = (int)outY - visualY;

					bool alreadyCaptured = false;
					for(int i = (int)tilesToExpand.size() - 1; i >= 0; i--) {
						if(tilesToExpand[i].Tile == hdBehindData.Tile &&
						   tilesToExpand[i].startX == startX &&
						   tilesToExpand[i].startY == startY &&
						   tilesToExpand[i].oamIndex == hdBehindData.OamIndex) {
							alreadyCaptured = true;
							break;
						}
					}

					if(!alreadyCaptured) {
						uint8_t behindPixelZ = 20 + (hdBehindData.SnesPriorityLevel * 4);
						if(hdBehindData.IsHighPriority) behindPixelZ += 2;
						tilesToExpand.push_back({ hdBehindData.Tile, startX, startY, behindPixelZ,
												  hdBehindData.HFlip, hdBehindData.VFlip, hdBehindData.BaseColor, hdBehindData.OamIndex });
					}
				}
			}

			if(setTex) {
				// texture : melangee a la couleur d'origine si elle est transparente ou alpha= < 1 ; couleurs du bloc calculees d'un coup
				uint32_t texBlk[16 * 16];
				const bool blkOk = scale <= 16;
				if(blkOk) SnesHdSetTexBlock(*setTex, setTexWX, setTexWY, scale, setTexFrame, texBlk);
				for(uint32_t sy2 = 0; sy2 < scale; sy2++) {
					for(uint32_t sx2 = 0; sx2 < scale; sx2++) {
						const uint32_t pi = (outY * scale + sy2) * outWidth + (outX * scale + sx2);
						if(pixelZ < _zBuffer[pi]) continue;
						uint32_t tc = blkOk ? texBlk[sy2 * scale + sx2] : setTexColor(*setTex, setTexWX, setTexWY, sx2, sy2);
						uint32_t a = (uint32_t)((float)(tc >> 24) * setTex->Alpha + 0.5f);
						const uint32_t base = sdColor | 0xFF000000u;
						if(a < 255) {
							const uint32_t ia = 255 - a;
							const uint32_t rr = (((tc >> 16) & 0xFF) * a + ((base >> 16) & 0xFF) * ia) / 255;
							const uint32_t gg = (((tc >> 8) & 0xFF) * a + ((base >> 8) & 0xFF) * ia) / 255;
							const uint32_t bb = ((tc & 0xFF) * a + (base & 0xFF) * ia) / 255;
							tc = (rr << 16) | (gg << 8) | bb;
						}
						out[pi] = tc | 0xFF000000u;
						_zBuffer[pi] = pixelZ;
					}
				}
			} else {
			// Rendu standard du pixel : ApplyFilterSpritesStandard gère l'effacement du sprite natif
			// et la restauration de UnderlyingColor (évite les empreintes noires sous les sprites HD).
			ApplyFilterSpritesStandard(outX, outY, scale, outWidth, sdColor, hdData, pixelZ, out);
			}
		}
	} 

	_prepLoopMs += msSince(tPrep1);
	const auto tPrep2 = std::chrono::steady_clock::now();
	// ====================================================================
	// ÉTAPE 2 : INJECTION DES ADDITIONS HD
	// ====================================================================
	if(_framePack) {
		bool overscanFrame = console->GetPpu()->GetState().OverscanMode;

		// Queues figees par SnesPpu::SendFrame (hdReadIndex lu au debut du filtre)
		for(const auto& add : _framePack->ActiveAdditionsQueues[hdReadIndex]) {
			SnesHdPackTileInfo* hdTile = SnesHdPackLoader::GetHdTile(
				add.MemoryHash,
				add.PaletteHash,
				SnesBpp::Bpp4,
				false,
				true,
				add.HFlip,
				add.VFlip
			);

			if(hdTile && hdTile->Bitmap != nullptr && !hdTile->HdTileData.empty()) {
				uint8_t pixelZ = 20 + (add.Priority * 4);

				int finalScreenX = add.ScreenX + sprOffsetX;
				int finalScreenY = (overscanFrame ? (add.ScreenY - 1) : (add.ScreenY + 7)) + sprOffsetY;

				tilesToExpand.push_back({
					hdTile,
					finalScreenX,
					finalScreenY,
					pixelZ,
					add.HFlip,
					add.VFlip,
					0,
					128
				});
			}
		}

		// ====================================================================
		// INJECTION DE TOUS LES SPRITES HD DE LA FRAME (ActiveSpritesQueues - double-buffered)
		// Résout la superposition de 3+ sprites (mini-map Mario Kart, Zelda, etc.)
		// ====================================================================
		const uint8_t* pSpritePri = console->GetPpu()->GetCurrentSpritePriorities();

		for(const auto& spr : _framePack->ActiveSpritesQueues[hdReadIndex]) {
			if(spr.HdTile == nullptr || spr.HdTile->HdTileData.empty()) continue;
			if(anySprHide && spr.OamIndex < 128 && sprHide[spr.OamIndex]) continue; // <m7model>sprite= : remplace par le modele

			// Coordonnées exactes de la tuile 8x8 dans le repère de tilesToExpand
			int tileStartX = spr.StartX + sprOffsetX;
			int tileStartY = spr.StartY + sprOffsetY;

			// Déduplication : évite d'ajouter deux fois la même tuile pour le même sprite au même emplacement
			bool alreadyCaptured = false;
			for(int i = (int)tilesToExpand.size() - 1; i >= 0; i--) {
				if(tilesToExpand[i].Tile == spr.HdTile &&
				   tilesToExpand[i].startX == tileStartX &&
				   tilesToExpand[i].startY == tileStartY &&
				   tilesToExpand[i].oamIndex == spr.OamIndex) {
					alreadyCaptured = true;
					break;
				}
			}
			if(alreadyCaptured) continue;

			// Calcul du Z-index cohérent avec Step 1
			uint8_t mappedPrio = pSpritePri[spr.SnesPriority & 3];
			uint8_t sprPixelZ  = 20 + (mappedPrio * 4);
			if(spr.SnesPriority >= 2) sprPixelZ += 2;

			tilesToExpand.push_back({
				spr.HdTile,
				tileStartX,
				tileStartY,
				sprPixelZ,
				spr.HFlip,
				spr.VFlip,
				0,
				spr.OamIndex
			});
		}
	}

	_prepAddMs += msSince(tPrep2);
	const auto tPrep3 = std::chrono::steady_clock::now();
	// ====================================================================
	// ÉTAPE 3 : PASSE DE RENDU UNIFIÉE ET TRIÉE PAR Z-INDEX ASCENDANT
	// ====================================================================
	struct RenderTask
	{
		int zIndex;
		int type;     // 0 = Background, 1 = Tile/Sprite, 2 = <2DOverlay>, 3 = <3DParticles>, 4 = <m7relief>, 5 = <m7billboard>, 6 = <m7model>, 7 = <m7model> GPU, 8 = <m7Effect>
		int oamIndex; // Utilisé pour ordonner les sprites de même ZIndex
		size_t index; // Index dans le vecteur source
	};

	// ====================================================================
	// <2DOverlay> : SIMULATION DES PARTICULES (sequentielle, une fois par frame, avant la composition)
	// ====================================================================
	auto& hdOverlays = _framePack->Overlays;
	std::vector<char> ovActive(hdOverlays.size(), 0);
	{
		const float ovDt = 1.0f / 60.0f;
		const float kPi = 3.14159265f;
		auto ovSpawn = [&](SnesHdOverlayInfo& ov) {
			SnesHdParticle p;
			p.X = (ov.SpawnX + ov.Rand() * ov.SpawnW) * ov.FieldWidthPx;
			p.Y = (ov.SpawnY + ov.Rand() * ov.SpawnH) * ov.FieldHeightPx;
			float sp = ov.RandRange(ov.SpeedMin, ov.SpeedMax);
			float ang = ov.RandRange(ov.AngleMin, ov.AngleMax) * kPi / 180.0f;
			p.VX = std::cos(ang) * sp;
			p.VY = std::sin(ang) * sp;
			p.Life = std::max(0.05f, ov.RandRange(ov.LifeMin, ov.LifeMax));
			p.Size = 1.0f + ov.SizeRandom * (ov.Rand() * 2.0f - 1.0f);
			p.Rot = ov.RandRange(ov.RotationMin, ov.RotationMax) * kPi / 180.0f;
			p.Spin = ov.RandRange(ov.SpinMin, ov.SpinMax) * kPi / 180.0f;
			p.Seed1 = ov.Rand() * 2.0f * kPi;
			p.Seed2 = ov.Rand() * 2.0f * kPi;
			ov.Particles.push_back(p);
		};
		auto ovStep = [&](SnesHdOverlayInfo& ov) {
			ov.Time += ovDt;
			ov.SpawnAcc += ov.Rate * ovDt;
			while(ov.SpawnAcc >= 1.0f) {
				ov.SpawnAcc -= 1.0f;
				if((int)ov.Particles.size() < ov.MaxParticles) ovSpawn(ov);
			}
			const float tw = 2.0f * kPi * ov.TurbulenceFreq;
			for(size_t k = 0; k < ov.Particles.size();) {
				SnesHdParticle& p = ov.Particles[k];
				p.Age += ovDt;
				if(p.Age >= p.Life) { p = ov.Particles.back(); ov.Particles.pop_back(); continue; }
				p.VX += ov.GravityX * ovDt;
				p.VY += ov.GravityY * ovDt;
				float tx = 0, ty = 0;
				if(ov.Turbulence != 0.0f) {
					tx = ov.Turbulence * std::sin(tw * ov.Time + p.Seed1);
					ty = ov.Turbulence * std::cos(tw * 0.73f * ov.Time + p.Seed2);
				}
				p.EVX = p.VX + ov.WindX + tx; p.EVY = p.VY + ov.WindY + ty; // vitesse effective (stretch=)
				p.X += p.EVX * ovDt;
				p.Y += p.EVY * ovDt;
				p.Rot += p.Spin * ovDt;
				p.X = std::fmod(p.X, ov.FieldWidthPx); if(p.X < 0) p.X += ov.FieldWidthPx;
				p.Y = std::fmod(p.Y, ov.FieldHeightPx); if(p.Y < 0) p.Y += ov.FieldHeightPx;
				k++;
			}
		};

		for(size_t i = 0; i < hdOverlays.size(); i++) {
			SnesHdOverlayInfo& ov = *hdOverlays[i];
			ov.Active = ov.MatchesCondition();
			if(!ov.Active) continue; // effet fige tant que sa condition est fausse
			if(ov.IsTorch) { // torche : ancrage propre (periode 1024), pas de particules
				ov.Time += 1.0f / 60.0f;
				if(ov.Layer >= 1 && ov.Layer <= 4) {
					const int li = ov.Layer - 1;
					const uint32_t tl = std::min<uint32_t>((uint32_t)std::max(0.0f, ov.TorchY), 239u);
					const int scx = _framePack->ScreenInfo.ScanlineHScroll[tl][li];
					const int scy = _framePack->ScreenInfo.ScanlineVScroll[tl][li];
					if(ov.HaveScroll) {
						const int dx = (((scx - ov.LastScrollX) % 1024) + 1536) % 1024 - 512;
						const int dy = (((scy - ov.LastScrollY) % 1024) + 1536) % 1024 - 512;
						if(std::abs(dx) <= 64) ov.OffsetX += (float)dx * ov.SpeedX;
						if(std::abs(dy) <= 64) ov.OffsetY += (float)dy * ov.SpeedY;
						ov.OffsetX = std::fmod(ov.OffsetX, 1024.0f);
						ov.OffsetY = std::fmod(ov.OffsetY, 1024.0f);
					}
					ov.LastScrollX = scx; ov.LastScrollY = scy; ov.HaveScroll = true;
				}
				continue;
			}
			if(ov.IsDistortion || ov.IsRays || ov.IsAurora || ov.IsPlainScreen || ov.IsEllipse || ov.IsNoise) { ov.Time += 1.0f / 60.0f; continue; } // distorsion : appliquee plus tard sur l'image finale, pas de particules
			ovActive[i] = 1;
			ov.FieldWidthPx = (float)cropWidth * ov.FieldW;
			ov.FieldHeightPx = (float)cropHeight * ov.FieldH;

			if(!ov.Initialized) {
				ov.Initialized = true;
				ov.Rng ^= (uint32_t)(i + 1) * 2654435761u;
				if(ov.Prewarm) {
					int steps = (int)std::min(ov.LifeMax * 60.0f, 900.0f);
					for(int s = 0; s < steps; s++) ovStep(ov);
				}
			}

			// Ancrage : le defilement de la couche (x SpeedX/SpeedY) S'AJOUTE au mouvement propre
			if(ov.Layer >= 1 && ov.Layer <= 4) {
				int li = ov.Layer - 1;
				uint32_t line = std::min<uint32_t>(srcY + cropHeight / 2, 239);
				int scx = _framePack->ScreenInfo.ScanlineHScroll[line][li];
				int scy = _framePack->ScreenInfo.ScanlineVScroll[line][li];
				if(ov.HaveScroll) {
					int dx = (((scx - ov.LastScrollX) % 1024) + 1536) % 1024 - 512; // registres de scroll sur 10 bits
					int dy = (((scy - ov.LastScrollY) % 1024) + 1536) % 1024 - 512;
					// Saut brutal (changement de salle/zone) : non repercute
					if(std::abs(dx) <= 64) ov.OffsetX += (float)dx * ov.SpeedX;
					if(std::abs(dy) <= 64) ov.OffsetY += (float)dy * ov.SpeedY;
					ov.OffsetX = std::fmod(ov.OffsetX, ov.FieldWidthPx);
					ov.OffsetY = std::fmod(ov.OffsetY, ov.FieldHeightPx);
				}
				ov.LastScrollX = scx;
				ov.LastScrollY = scy;
				ov.HaveScroll = true;
			}

			ovStep(ov);
		}
	}

	// <2DPerspective> : ancrage par ligne SNES (etape 3). Delta de defilement de la couche, cumule (saut > 64 ignore), comme <2DOverlay>
	for(auto& ppPtr : _framePack->Perspectives) {
		SnesHdPerspectiveInfo& pp = *ppPtr;
		if(pp.AnchorLayer < 1 || pp.AnchorLayer > 4) continue;
		const int li = pp.AnchorLayer - 1;
		if(pp.OffX.size() != 240) { pp.OffX.assign(240, 0.0f); pp.OffY.assign(240, 0.0f); pp.LastSX.assign(240, 0); pp.LastSY.assign(240, 0); pp.HaveScroll = false; }
		for(int L = 0; L < 240; L++) {
			const int scx = _framePack->ScreenInfo.ScanlineHScroll[L][li];
			const int scy = _framePack->ScreenInfo.ScanlineVScroll[L][li];
			if(pp.HaveScroll) {
				const int dx = (((scx - pp.LastSX[L]) % 1024) + 1536) % 1024 - 512; // registres de scroll sur 10 bits
				const int dy = (((scy - pp.LastSY[L]) % 1024) + 1536) % 1024 - 512;
				if(std::abs(dx) <= 64) pp.OffX[L] += (float)dx * pp.SpeedX;
				if(std::abs(dy) <= 64) pp.OffY[L] += (float)dy * pp.SpeedY;
				pp.OffX[L] = std::fmod(pp.OffX[L], 1024.0f);
				pp.OffY[L] = std::fmod(pp.OffY[L], 1024.0f);
			}
			pp.LastSX[L] = scx;
			pp.LastSY[L] = scy;
		}
		pp.HaveScroll = true;
		static uint32_t anchDiagFrame = 0;
		if((anchDiagFrame++ % 300) == 0 && pp.OffX.size() == 240) {
			MessageManager::Log("[2DPerspective] ancrage layer " + std::to_string(pp.AnchorLayer) + " : scroll X ligne 150 = " + std::to_string(pp.LastSX[150]) + ", decalage X = " + std::to_string(pp.OffX[150]) + ", decalage Y = " + std::to_string(pp.OffY[150]) + ", speedX = " + std::to_string(pp.SpeedX) + ".");
		}
	}

	// <2DLiquid> : etat par image (activite, temps, zone, surface par colonne, bulles). Dessin par bande (tache type 9).
	auto liqHash = [](uint32_t v) -> uint32_t { v ^= v >> 16; v *= 0x7feb352du; v ^= v >> 15; v *= 0x846ca68bu; v ^= v >> 16; return v; };
	// <2DLiquid> mask=1 : alpha du <background> de meme prio, par Z (rempli avant la composition, voir plus bas)
	std::vector<std::vector<uint8_t>> bgCover(256);
	std::vector<int64_t> bgKey(256, -1); // maskcolor par Z (-1 = pas de couleur cle)
	for(auto& liqPtr : _framePack->Liquids) {
		SnesHdLiquidInfo& liq = *liqPtr;
		liq.Active = liq.MatchesCondition();
		liq.Bubbles.clear();
		if(!liq.Active) continue;
		liq.Time += 1.0f / 60.0f;
		const float S = (float)scale; // pixels HD par pixel SNES
		const float twoPi = 6.2831853f;
		const float degToRad = 3.14159265f / 180.0f;
		liq.Col0 = (uint32_t)std::clamp(liq.XMin * (float)outWidth, 0.0f, (float)outWidth);
		liq.Col1 = (uint32_t)std::clamp(liq.XMax * (float)outWidth, 0.0f, (float)outWidth);
		if(liq.Col0 >= liq.Col1 || hdHeight == 0) { liq.Active = false; continue; }
		if(liq.IsTop) {
			liq.RowMin = (uint32_t)std::clamp(liq.YMin * S, 0.0f, (float)hdHeight);
			liq.RowMax = (uint32_t)std::clamp(liq.YMax * S, 0.0f, (float)hdHeight);
			liq.Surface.clear();
			continue;
		}
		liq.Surface.assign(outWidth, 0.0f);
		float top = 1e9f;
		for(uint32_t x = liq.Col0; x < liq.Col1; x++) {
			const float xN = (float)x / S;
			const float sv = liq.Level + liq.Amp * std::sin(twoPi * (xN / liq.Wave + liq.Speed * liq.Time) + liq.Phase * degToRad);
			liq.Surface[x] = sv;
			top = std::min(top, sv);
		}
		const float glowMargin = liq.Glow > 0.0f ? liq.GlowRadius : 0.0f;
		liq.RowMin = (uint32_t)std::clamp(std::floor((top - glowMargin) * S), 0.0f, (float)hdHeight);
		liq.RowMax = hdHeight;

		// Bulles : position deterministe (hash de l'index + temps), donc stable en savestate et rewind
		const float bottom = liq.Level + liq.Depth * 0.7f;
		for(int b = 0; b < liq.BubbleCount; b++) {
			const uint32_t h1 = liqHash((uint32_t)b * 2654435761u + 1u);
			const uint32_t h2 = liqHash(h1 + 0x9E3779B9u);
			const uint32_t h3 = liqHash(h2 + 0x85EBCA6Bu);
			const float r1 = (float)(h1 & 0xFFFF) / 65535.0f;
			const float r2 = (float)(h2 & 0xFFFF) / 65535.0f;
			const float r3 = (float)(h3 & 0xFFFF) / 65535.0f;
			const float period = 1.0f / std::max(0.05f, liq.BubbleRise * (0.6f + 0.8f * r2));
			const float u = liq.Time / period + r3;
			const float ph = u - std::floor(u);
			const uint32_t xh = liq.Col0 + (uint32_t)(r1 * (float)(liq.Col1 - liq.Col0 - 1));
			const float sY = liq.Surface[xh];
			SnesHdLiquidBubble bub;
			bub.X = (float)xh;
			if(ph < 0.9f) {
				bub.Y = (bottom + (sY - bottom) * (ph / 0.9f)) * S;
				bub.R = liq.BubbleSize * S * 0.8f;
				bub.A = 1.0f;
				bub.Ring = false;
			} else {
				const float e = (ph - 0.9f) / 0.1f;
				bub.Y = sY * S;
				bub.R = liq.BubbleSize * S * (1.0f + 1.5f * e);
				bub.A = 1.0f - e;
				bub.Ring = true;
			}
			liq.Bubbles.push_back(bub);
		}
	}

	// <2DPerspective> : dessin d'une bande de lignes HD (tache type 10, triee par ZIndex). Etape 2 : sol, sans ancrage
	auto renderPerspectiveBand = [&](size_t ppIndex, uint32_t bandY0, uint32_t bandY1) {
		const SnesHdPerspectiveInfo& pp = *_framePack->Perspectives[ppIndex];
		const SnesHdPackBitmapInfo* tex = pp.Texture;
		if(!tex || tex->Width == 0 || tex->Height == 0 || tex->PixelData.size() < (size_t)tex->Width * tex->Height) {
			static bool ppBadLogged = false;
			if(!ppBadLogged) { ppBadLogged = true; MessageManager::Log("[2DPerspective] texture invalide ou vide : " + std::string(tex ? "pixels " + std::to_string(tex->PixelData.size()) : "aucune image") + "."); }
			return;
		}
		const int texW = (int)tex->Width, texH = (int)tex->Height;
		const float S = (float)scale;
		const uint8_t z = (uint8_t)std::clamp(pp.ZIndex, 0, 255);
		if(pp.Wall) {
			// paroi verticale (side=left|right) : la profondeur va vers le bord de l'ecran, la hauteur est centree sur cy
			const bool right = pp.WallRight;
			const float xv = pp.HorizonSet ? pp.Horizon : (float)outWidth / (2.0f * S); // colonne de fuite (lignes SNES)
			const float cyN = pp.CySet ? pp.Cy : (float)hdHeight / (2.0f * S);          // centre vertical (lignes SNES)
			const float limitX = right ? xv + pp.LimitOffset : xv - pp.LimitOffset;     // premiere colonne dessinee
			const float farX = right ? (float)outWidth / S : 0.0f;                      // bord lointain de l'ecran
			float sScale = 1.0f;
			if(pp.Repeat > 0.0f) {
				const float kFar = pp.Depth / std::max(1.0f, std::fabs(farX - xv));
				const float kLimit = pp.Depth / std::max(1.0f, std::fabs(limitX - xv));
				if(kLimit > kFar) sScale = pp.Repeat * (float)texW / (kLimit - kFar);
			}
			const int line = std::clamp((int)cyN, 0, 239);
			const bool anchoredW = pp.AnchorLayer >= 1 && pp.OffX.size() == 240;
			const float offD = anchoredW ? pp.OffX[line] : 0.0f; // defilement le long du mur (texels)
			const float offL = anchoredW ? pp.OffY[line] : 0.0f; // defilement vertical (texels)
			const float fogR = (float)((pp.Fog >> 16) & 0xFF);
			const float fogG = (float)((pp.Fog >> 8) & 0xFF);
			const float fogB = (float)(pp.Fog & 0xFF);
			auto packW = [](float r, float g, float b) -> uint32_t {
				const uint32_t R = (uint32_t)std::clamp(r + 0.5f, 0.0f, 255.0f);
				const uint32_t G = (uint32_t)std::clamp(g + 0.5f, 0.0f, 255.0f);
				const uint32_t B = (uint32_t)std::clamp(b + 0.5f, 0.0f, 255.0f);
				return 0xFF000000u | (R << 16) | (G << 8) | B;
			};
			uint32_t ppDrawnBand = 0;
			for(uint32_t r = bandY0; r < bandY1; r++) {
				const float yN = ((float)r + 0.5f) / S;
				const float lat = yN - cyN;
				uint32_t* row = out + (size_t)r * outWidth;
				for(uint32_t x = 0; x < outWidth; x++) {
					if(z < _zBuffer[(size_t)r * outWidth + x]) continue;
					const float xN = ((float)x + 0.5f) / S;
					if(right ? xN < limitX : xN > limitX) continue;
					const float dx = right ? xN - xv : xv - xN; // distance a la colonne de fuite
					if(dx <= 0.0f) continue;
					const float kL = pp.Depth / dx;   // facteur de profondeur : hauteur
					const float kD = kL * sScale;     // profondeur : x echelle repeat (seule la profondeur est repetee)
					int tx = (int)std::floor(kD + offD);
					if(pp.TileX) { tx %= texW; if(tx < 0) tx += texW; }
					else if(tx < 0 || tx >= texW) continue;
					int ty = (int)std::floor(lat * kL + offL);
					if(pp.TileY) { ty %= texH; if(ty < 0) ty += texH; }
					else if(ty < 0 || ty >= texH) continue;
					const uint32_t c = tex->PixelData[(size_t)ty * texW + tx];
					const float a = ((float)((c >> 24) & 0xFF) / 255.0f) * pp.Alpha;
					if(a <= 0.0f) continue;
					float fogF = 0.0f;
					if(pp.FogRange > 0.0f) fogF = std::clamp(1.0f - std::fabs(xN - limitX) / pp.FogRange, 0.0f, 1.0f);
					float sr = (float)((c >> 16) & 0xFF), sg = (float)((c >> 8) & 0xFF), sb = (float)(c & 0xFF);
					if(fogF > 0.0f) {
						sr += (fogR - sr) * fogF;
						sg += (fogG - sg) * fogF;
						sb += (fogB - sb) * fogF;
					}
					const uint32_t dst = row[x];
					const float dr = (float)((dst >> 16) & 0xFF), dg = (float)((dst >> 8) & 0xFF), db = (float)(dst & 0xFF);
					row[x] = packW(dr + (sr - dr) * a, dg + (sg - dg) * a, db + (sb - db) * a);
					ppDrawnBand++;
					if(a >= 0.5f) _zBuffer[(size_t)r * outWidth + x] = z;
				}
			}
			SnesHdPerspectiveDrawn += ppDrawnBand;
			return;
		}
		const float cx = (float)outWidth / (2.0f * S);     // centre horizontal (lignes SNES)
		const bool ceil = pp.Ceiling;
		// sol : limite = Horizon + N, la profondeur croit vers le bas. plafond : limite = Horizon - N, la profondeur croit vers le haut
		const float limitY = ceil ? pp.Horizon - pp.LimitOffset : pp.Horizon + pp.LimitOffset;  // derniere ligne (plafond) ou premiere ligne (sol), en lignes SNES
		const float farY = ceil ? 0.0f : (float)hdHeight / S; // bord lointain de l'ecran, en lignes SNES
		const uint32_t limitRow = (uint32_t)std::max(0.0f, std::ceil(limitY * S));
		const uint32_t r0 = ceil ? bandY0 : std::max(bandY0, limitRow);
		const uint32_t r1 = ceil ? std::min(bandY1, limitRow) : bandY1;
		if(r0 >= r1) return;
		// repeat=N : echelle commune (carres conserves) pour que N repetitions tiennent entre la limite et le bas de l'ecran
		float sScale = 1.0f;
		if(pp.Repeat > 0.0f) {
			const float kFar = pp.Depth / std::max(1.0f, ceil ? pp.Horizon - farY : farY - pp.Horizon);
			const float kLimit = pp.Depth / std::max(1.0f, std::fabs(limitY - pp.Horizon));
			if(kLimit > kFar) sScale = pp.Repeat * (float)texH / (kLimit - kFar);
		}
		const float fogR = (float)((pp.Fog >> 16) & 0xFF);
		const float fogG = (float)((pp.Fog >> 8) & 0xFF);
		const float fogB = (float)(pp.Fog & 0xFF);
		uint32_t ppDrawnBand = 0;
		auto pack = [](float r, float g, float b) -> uint32_t {
			const uint32_t R = (uint32_t)std::clamp(r + 0.5f, 0.0f, 255.0f);
			const uint32_t G = (uint32_t)std::clamp(g + 0.5f, 0.0f, 255.0f);
			const uint32_t B = (uint32_t)std::clamp(b + 0.5f, 0.0f, 255.0f);
			return 0xFF000000u | (R << 16) | (G << 8) | B;
		};
		for(uint32_t r = r0; r < r1; r++) {
			const float yN = ((float)r + 0.5f) / S;   // centre de la ligne HD, en lignes SNES
			if(ceil ? yN > limitY : yN < limitY) continue;
			const float dy = ceil ? pp.Horizon - yN : yN - pp.Horizon;
			if(dy <= 0.0f) continue;
			const float kX = pp.Depth / dy;           // facteur de profondeur (1 a la distance Depth) : largeur
			const float k = kX * sScale;              // profondeur : x echelle repeat (seule la hauteur est repetee)
			const int line = std::clamp((int)yN, 0, 239);
			const bool anchored = pp.AnchorLayer >= 1 && pp.OffX.size() == 240;
			const float offU = anchored ? pp.OffX[line] : 0.0f; // defilement horizontal (texels)
			const float offV = anchored ? pp.OffY[line] : 0.0f; // defilement vertical (texels)
			// Fondu : couleur du brouillard a limit, texture pure a limit + FogRange
			float fogF = 0.0f;
			if(pp.FogRange > 0.0f) fogF = std::clamp(1.0f - std::fabs(yN - limitY) / pp.FogRange, 0.0f, 1.0f);
			int ty = (int)std::floor(k + offV);
			if(pp.TileY) { ty %= texH; if(ty < 0) ty += texH; }
			else if(ty < 0 || ty >= texH) continue;
			uint32_t* row = out + (size_t)r * outWidth;
			for(uint32_t x = 0; x < outWidth; x++) {
				if(z < _zBuffer[(size_t)r * outWidth + x]) continue;
				const float xN = ((float)x + 0.5f) / S;
				int tx = (int)std::floor((xN - cx) * kX + offU);
				if(pp.TileX) { tx %= texW; if(tx < 0) tx += texW; }
				else if(tx < 0 || tx >= texW) continue;
				const uint32_t c = tex->PixelData[(size_t)ty * texW + tx];
				const float a = ((float)((c >> 24) & 0xFF) / 255.0f) * pp.Alpha;
				if(a <= 0.0f) continue;
				float sr = (float)((c >> 16) & 0xFF), sg = (float)((c >> 8) & 0xFF), sb = (float)(c & 0xFF);
				if(fogF > 0.0f) {
					sr += (fogR - sr) * fogF;
					sg += (fogG - sg) * fogF;
					sb += (fogB - sb) * fogF;
				}
				const uint32_t dst = row[x];
				const float dr = (float)((dst >> 16) & 0xFF), dg = (float)((dst >> 8) & 0xFF), db = (float)(dst & 0xFF);
				row[x] = pack(dr + (sr - dr) * a, dg + (sg - dg) * a, db + (sb - db) * a);
				ppDrawnBand++;
				if(a >= 0.5f) _zBuffer[(size_t)r * outWidth + x] = z;
			}
		}
		SnesHdPerspectiveDrawn += ppDrawnBand;
	};

	// <2DLiquid> : dessin d'une bande de lignes HD (tache type 9, triee par ZIndex comme les overlays)
	auto renderLiquidBand = [&](size_t liqIndex, uint32_t bandY0, uint32_t bandY1) {
		const SnesHdLiquidInfo& liq = *_framePack->Liquids[liqIndex];
		const float S = (float)scale;
		const float twoPi = 6.2831853f;
		const float degToRad = 3.14159265f / 180.0f;
		const uint8_t z = (uint8_t)std::clamp(liq.ZIndex, 0, 255);
		const uint32_t r0 = std::max(bandY0, liq.RowMin);
		const uint32_t r1 = std::min(bandY1, liq.RowMax);
		if(r0 >= r1 || liq.Col0 >= liq.Col1) return;
		const SnesHdPackBitmapInfo* tex = (liq.Texture && liq.Texture->Width > 0 && liq.Texture->Height > 0 && liq.Texture->PixelData.size() >= (size_t)liq.Texture->Width * liq.Texture->Height) ? liq.Texture : nullptr;
		const int texW = tex ? (int)tex->Width : 0, texH = tex ? (int)tex->Height : 0;
		auto chanF = [](uint32_t c, int sh) -> float { return (float)((c >> sh) & 0xFF); };
		auto lerpF = [](float a, float b, float f) -> float { return a + (b - a) * f; };
		auto packF = [](float r, float g, float b) -> uint32_t {
			const uint32_t R = (uint32_t)std::clamp(r + 0.5f, 0.0f, 255.0f);
			const uint32_t G = (uint32_t)std::clamp(g + 0.5f, 0.0f, 255.0f);
			const uint32_t B = (uint32_t)std::clamp(b + 0.5f, 0.0f, 255.0f);
			return 0xFF000000u | (R << 16) | (G << 8) | B;
		};
		// Texture repetee, premultipliee : superpose sur (r, g, b)
		auto sampleTex = [&](float u, float v, float& r, float& g, float& b) {
			int tx = (int)std::floor(u) % texW; if(tx < 0) tx += texW;
			int ty = (int)std::floor(v) % texH; if(ty < 0) ty += texH;
			const uint32_t c = tex->PixelData[(size_t)ty * texW + tx];
			const float a = chanF(c, 24) / 255.0f;
			r = chanF(c, 16) + r * (1.0f - a);
			g = chanF(c, 8) + g * (1.0f - a);
			b = chanF(c, 0) + b * (1.0f - a);
		};
		const float glowR = std::max(1.0f, liq.GlowRadius);
		const float gR = lerpF(chanF(liq.Color, 16), 255.0f, 0.5f);
		const float gG = lerpF(chanF(liq.Color, 8), 255.0f, 0.5f);
		const float gB = lerpF(chanF(liq.Color, 0), 255.0f, 0.5f);
		const float rippleStrength = std::min(1.0f, liq.Amp / 6.0f);
		const float zoneH = std::max(1.0f, liq.YMax - liq.YMin);
		// mask=1 : couverture du background de meme Z (vide si pas de masque pour ce Z)
		const std::vector<uint8_t>& cover = bgCover[z];
		const bool useMask = liq.MaskBg && !cover.empty();
		for(uint32_t r = r0; r < r1; r++) {
			const float yN = (float)r / S;
			uint32_t* row = out + (size_t)r * outWidth;
			const uint8_t* ign = ign2dOn ? &s_ign2D[(size_t)r * outWidth] : nullptr; // <Ignore2DOverlays>
			for(uint32_t x = liq.Col0; x < liq.Col1; x++) {
				if(ign && ign[x]) continue;
				if(z < _zBuffer[(size_t)r * outWidth + x]) continue;
				// Masque : le pixel de fond opaque (alpha a) reste visible, l'eau ne couvre que (255 - a)
				float maskK = 1.0f;
				if(useMask) {
					const uint8_t a = cover[(size_t)r * outWidth + x];
					if(a == 255) continue;
					maskK = (255.0f - (float)a) / 255.0f;
				}
				const float xN = (float)x / S;
				const uint32_t dst = row[x];
				const float dr = chanF(dst, 16), dg = chanF(dst, 8), db = chanF(dst, 0);
				float rr, gg, bb;
				if(!liq.IsTop) {
					const float s = liq.Surface[x];
					if(yN < s) {
						// Halo au-dessus de la surface (additif, s'estompe avec la distance)
						if(liq.Glow > 0.0f) {
							const float d = (s - yN) / glowR;
							if(d < 1.0f) {
								const float g = liq.Glow * (1.0f - d) * (1.0f - d);
								row[x] = packF(dr + gR * g, dg + gG * g, db + gB * g);
							}
						}
						continue;
					}
					const float depth = std::clamp((yN - s) / liq.Depth, 0.0f, 1.0f);
					rr = lerpF(chanF(liq.Color, 16), chanF(liq.Deep, 16), depth);
					gg = lerpF(chanF(liq.Color, 8), chanF(liq.Deep, 8), depth);
					bb = lerpF(chanF(liq.Color, 0), chanF(liq.Deep, 0), depth);
					if(tex) sampleTex((xN + liq.ScrollX * liq.Time) / liq.TexScale, (yN - s) / liq.TexScale, rr, gg, bb);
					if(yN - s < 1.0f) {
						rr = lerpF(rr, 255.0f, liq.Foam);
						gg = lerpF(gg, 255.0f, liq.Foam);
						bb = lerpF(bb, 255.0f, liq.Foam);
					}
				} else {
					// view=top : degrade par profondeur dans la zone + ondulations croisees
					const float depth = std::clamp((yN - liq.YMin) / zoneH, 0.0f, 1.0f);
					rr = lerpF(chanF(liq.Color, 16), chanF(liq.Deep, 16), depth);
					gg = lerpF(chanF(liq.Color, 8), chanF(liq.Deep, 8), depth);
					bb = lerpF(chanF(liq.Color, 0), chanF(liq.Deep, 0), depth);
					if(liq.NormalMode) {
						// [normal=1] vaguelettes : hauteur a 3 trains d'ondes, normale par pixel, refraction de la texture, eclairage et reflet
						const float p1 = twoPi * (xN / liq.Wave + liq.Speed * liq.Time) + liq.Phase * degToRad;
						const float p2 = twoPi * (yN / (liq.Wave * 0.6f) - 0.7f * liq.Speed * liq.Time);
						const float p3 = twoPi * ((xN + yN) / (liq.Wave * 1.7f) + 1.3f * liq.Speed * liq.Time);
						const float k1 = twoPi / liq.Wave, k2 = twoPi / (liq.Wave * 0.6f), k3 = twoPi / (liq.Wave * 1.7f);
						const float slope = 1.25f * std::max(0.01f, liq.Amp);
						const float hn = 0.5f * (std::sin(p1) + 0.6f * std::sin(p2) + 0.4f * std::sin(p3)); // hauteur normalisee -1..1
						const float dhdx = slope * (k1 * std::cos(p1) + 0.4f * k3 * std::cos(p3));
						const float dhdy = slope * (0.6f * k2 * std::cos(p2) + 0.4f * k3 * std::cos(p3));
						float nx = -dhdx, ny = -dhdy, nz = 1.0f;
						const float nlen = 1.0f / std::sqrt(nx * nx + ny * ny + nz * nz);
						nx *= nlen; ny *= nlen; nz *= nlen;
						if(tex) {
							sampleTex((xN + dhdx * liq.Refract + liq.ScrollX * liq.Time) / liq.TexScale, (yN - liq.YMin + dhdy * liq.Refract) / liq.TexScale, rr, gg, bb);
						}
						// eclairage : lumiere venant du haut-gauche
						const float ll = 1.0f / std::sqrt(0.45f * 0.45f + 0.55f * 0.55f + 0.70f * 0.70f);
						const float Lx = -0.45f * ll, Ly = -0.55f * ll, Lz = 0.70f * ll;
						const float diff = std::max(0.0f, nx * Lx + ny * Ly + nz * Lz);
						const float shade = 0.80f + 0.30f * diff;
						rr = std::min(255.0f, rr * shade); gg = std::min(255.0f, gg * shade); bb = std::min(255.0f, bb * shade);
						// reflet speculaire (Blinn) : H = normalise(L + V), V = (0, 0, 1)
						const float hx = Lx, hy = Ly, hz = Lz + 1.0f;
						const float hl = 1.0f / std::sqrt(hx * hx + hy * hy + hz * hz);
						const float ndh = std::max(0.0f, (nx * hx + ny * hy + nz * hz) * hl);
						const float spec = std::pow(ndh, 40.0f) * liq.Specular;
						rr = lerpF(rr, 255.0f, spec); gg = lerpF(gg, 255.0f, spec); bb = lerpF(bb, 255.0f, spec);
						// ecume sur les cretes
						const float crest = std::clamp((hn - 0.55f) / 0.35f, 0.0f, 1.0f) * liq.Foam * 0.6f;
						rr = lerpF(rr, 255.0f, crest); gg = lerpF(gg, 255.0f, crest); bb = lerpF(bb, 255.0f, crest);
					} else {
					const float w1 = std::sin(twoPi * (xN / liq.Wave + liq.Speed * liq.Time) + liq.Phase * degToRad);
					const float w2 = std::sin(twoPi * (yN / (liq.Wave * 0.6f) - 0.7f * liq.Speed * liq.Time));
					const float rip = 0.5f * (w1 + w2) * rippleStrength; // -k .. k
					if(rip >= 0.0f) {
						rr = lerpF(rr, 255.0f, rip * liq.Foam);
						gg = lerpF(gg, 255.0f, rip * liq.Foam);
						bb = lerpF(bb, 255.0f, rip * liq.Foam);
					} else {
						const float dk = 1.0f + rip * 0.3f;
						rr *= dk; gg *= dk; bb *= dk;
					}
					if(tex) sampleTex((xN + liq.ScrollX * liq.Time) / liq.TexScale, (yN - liq.YMin) / liq.TexScale, rr, gg, bb);
					}
				}
				const float la = liq.Alpha * maskK;
				row[x] = packF(lerpF(dr, rr, la), lerpF(dg, gg, la), lerpF(db, bb, la));
			}
		}

		// Bulles (view=side) : disque clair qui monte, puis anneau a l'eclatement
		for(const SnesHdLiquidBubble& bub : liq.Bubbles) {
			const int ra = (int)std::ceil(bub.R) + 1;
			const int bx = (int)bub.X, by = (int)bub.Y;
			const int ya = std::max((int)r0, by - ra), yb = std::min((int)r1 - 1, by + ra);
			const int xa = std::max((int)liq.Col0, bx - ra), xb = std::min((int)liq.Col1 - 1, bx + ra);
			for(int r = ya; r <= yb; r++) {
				uint32_t* row = out + (size_t)r * outWidth;
				const uint8_t* ignB = ign2dOn ? &s_ign2D[(size_t)r * outWidth] : nullptr;
				for(int x = xa; x <= xb; x++) {
					if(ignB && ignB[x]) continue;
					if(z < _zBuffer[(size_t)r * outWidth + x]) continue;
					const float d = std::sqrt((float)((x - bx) * (x - bx) + (r - by) * (r - by)));
					float a = 0.0f;
					if(!bub.Ring) {
						if(d <= bub.R) a = 0.55f * bub.A;
					} else {
						const float e = std::fabs(d - bub.R);
						if(e <= 1.0f) a = 0.9f * bub.A * (1.0f - e);
					}
					if(a <= 0.0f) continue;
					const uint32_t dst = row[x];
					const float dr = chanF(dst, 16), dg = chanF(dst, 8), db = chanF(dst, 0);
					row[x] = packF(lerpF(dr, 255.0f, a), lerpF(dg, 255.0f, a), lerpF(db, 255.0f, a));
				}
			}
		}
	};

	// Rendu d'un overlay sur une bande de lignes HD (appele par composeBand, en parallele)
	auto renderOverlayBand = [&](size_t ovIndex, uint32_t bandY0, uint32_t bandY1) {
		const SnesHdOverlayInfo& ov = *hdOverlays[ovIndex];
		const SnesHdPackBitmapInfo* tex = (ov.Texture && !ov.Texture->PixelData.empty() && ov.Texture->Width > 0) ? ov.Texture : nullptr;
		const float fW = ov.FieldWidthPx, fH = ov.FieldHeightPx;
		const float sc = (float)scale;
		const uint8_t z = (uint8_t)std::clamp(ov.ZIndex, 0, 255);
		const int texW = tex ? (int)tex->Width : 0, texH = tex ? (int)tex->Height : 0;

		for(const SnesHdParticle& p : ov.Particles) {
			const float t = p.Age / p.Life;
			const float sizeMul = p.Size * (ov.SizeStart + (ov.SizeEnd - ov.SizeStart) * t);
			if(sizeMul <= 0.001f) continue;
			float a = ov.AlphaStart + (ov.AlphaEnd - ov.AlphaStart) * t;
			if(ov.FadeIn > 0.0f && t < ov.FadeIn) a *= t / ov.FadeIn;
			if(ov.FadeOut > 0.0f && t > 1.0f - ov.FadeOut) a *= (1.0f - t) / ov.FadeOut;
			a *= ov.Alpha;
			if(a <= 0.002f) continue;

			auto lerpC = [&](int sh) {
				float c0 = (float)((ov.ColorStart >> sh) & 0xFF), c1 = (float)((ov.ColorEnd >> sh) & 0xFF);
				return (c0 + (c1 - c0) * t) / 255.0f;
			};
			const float tr = lerpC(16), tg = lerpC(8), tb = lerpC(0);

			float halfW, halfH;
			if(tex) { halfW = texW * 0.5f * sizeMul; halfH = texH * 0.5f * sizeMul; }
			else { halfW = halfH = ov.DotSize * sc * 0.5f * sizeMul; }
			// stretch= : trainee dans le sens du mouvement (longueur = vitesse x stretch, en pixels HD), la tete reste sur la particule
			float sUx = 0.0f, sUy = 0.0f, sL = 0.0f;
			if(ov.Stretch > 0.0f) {
				const float vl = std::sqrt(p.EVX * p.EVX + p.EVY * p.EVY);
				sL = vl * ov.Stretch * sc;
				if(sL > 0.5f) { sUx = p.EVX / vl; sUy = p.EVY / vl; } else sL = 0.0f;
			}
			const bool strk = sL > 0.0f;
			const float hl = halfH + sL * 0.5f; // demi-longueur le long du mouvement
			const bool rotated = strk || (p.Rot != 0.0f || p.Spin != 0.0f);
			const float radius = strk ? std::sqrt(halfW * halfW + hl * hl) : (rotated ? std::sqrt(halfW * halfW + halfH * halfH) : std::max(halfW, halfH));
			const float cosR = strk ? sUy : std::cos(p.Rot), sinR = strk ? -sUx : std::sin(p.Rot); // trainee : axe v de la texture = mouvement

			// Position affichee (pixels SNES) : position propre - decalage d'ancrage, dans le champ torique
			float sx = std::fmod(p.X - ov.OffsetX, fW); if(sx < 0) sx += fW;
			float sy = std::fmod(p.Y - ov.OffsetY, fH); if(sy < 0) sy += fH;

			// Dessin dans le champ et ses voisins immediats -> aucune couture aux bords
			for(int cyc = -1; cyc <= 1; cyc++) {
				for(int cxc = -1; cxc <= 1; cxc++) {
					const float pcx = (sx + cxc * fW + (float)dstX) * sc - sUx * sL * 0.5f;
					const float pcy = (sy + cyc * fH + (float)dstY) * sc - sUy * sL * 0.5f;
					int x0 = std::max(0, (int)std::floor(pcx - radius));
					int x1 = std::min((int)outWidth - 1, (int)std::ceil(pcx + radius));
					int y0 = std::max((int)bandY0, (int)std::floor(pcy - radius));
					int y1 = std::min((int)bandY1 - 1, (int)std::ceil(pcy + radius));
					if(x0 > x1 || y0 > y1) continue;

					for(int yy = y0; yy <= y1; yy++) {
						const float dy = (float)yy + 0.5f - pcy;
						for(int xx = x0; xx <= x1; xx++) {
							const float dx = (float)xx + 0.5f - pcx;
							float lx = dx, ly = dy;
							if(rotated) { lx = dx * cosR + dy * sinR; ly = -dx * sinR + dy * cosR; }

							float sa, sr, sg, sb;
							if(tex) {
								float u = lx / sizeMul + texW * 0.5f - 0.5f;
								float v = (strk ? ly * halfH / hl : ly) / sizeMul + texH * 0.5f - 0.5f;
								if(u < -0.5f || v < -0.5f || u > texW - 0.5f || v > texH - 0.5f) continue;
								int iu = (int)std::floor(u), iv = (int)std::floor(v);
								float fu = u - iu, fv = v - iv;
								float acc[4] = { 0, 0, 0, 0 };
								const int qx[4] = { iu, iu + 1, iu, iu + 1 }, qy[4] = { iv, iv, iv + 1, iv + 1 };
								const float wq[4] = { (1 - fu) * (1 - fv), fu * (1 - fv), (1 - fu) * fv, fu * fv };
								for(int q = 0; q < 4; q++) {
									int cxq = std::clamp(qx[q], 0, texW - 1), cyq = std::clamp(qy[q], 0, texH - 1);
									uint32_t c = tex->PixelData[(size_t)cyq * texW + cxq];
									float ca = (float)(c >> 24) * wq[q];
									acc[0] += ca; acc[1] += ((c >> 16) & 0xFF) * ca; acc[2] += ((c >> 8) & 0xFF) * ca; acc[3] += (c & 0xFF) * ca;
								}
								if(acc[0] <= 0.5f) continue;
								sa = acc[0] / 255.0f; sr = acc[1] / acc[0]; sg = acc[2] / acc[0]; sb = acc[3] / acc[0];
							} else {
								const float ly2 = strk ? std::max(0.0f, std::fabs(ly) - sL * 0.5f) : ly; // capsule si trainee
								float d = std::sqrt(lx * lx + ly2 * ly2) / halfW;
								if(d >= 1.0f) continue;
								float s = 1.0f - d * d;
								sa = s * s; sr = sg = sb = 255.0f;
							}

							const float aa = sa * a;
							if(aa < 0.004f) continue;
							const uint32_t idx = (uint32_t)yy * outWidth + (uint32_t)xx;
							if(z < _zBuffer[idx]) continue;

							const uint32_t dstC = out[idx];
							const float dr = (float)((dstC >> 16) & 0xFF), dg = (float)((dstC >> 8) & 0xFF), db = (float)(dstC & 0xFF);
							const float cr = sr * tr, cg = sg * tg, cb = sb * tb;
							float nr, ng, nb;
							if(ov.Additive) {
								nr = std::min(255.0f, dr + cr * aa); ng = std::min(255.0f, dg + cg * aa); nb = std::min(255.0f, db + cb * aa);
							} else {
								nr = dr + (cr - dr) * aa; ng = dg + (cg - dg) * aa; nb = db + (cb - db) * aa;
							}
							out[idx] = 0xFF000000 | ((uint32_t)(nr + 0.5f) << 16) | ((uint32_t)(ng + 0.5f) << 8) | (uint32_t)(nb + 0.5f);
						}
					}
				}
			}
		}
	};

	// Particule prete a dessiner (pixels HD), triee du plus loin au plus proche
	struct P3Draw { float Cx, Cy, HalfW, HalfH, A, R, G, B, Depth, GroundRow, Ux = 0, Uy = 0, HalfL = 0; }; // stretch= : U = axe queue -> tete, HalfL = demi-longueur
	std::vector<std::vector<P3Draw>> p3Draws(hdParts3D.size() * 2);
	{
		const float dt = 1.0f / 60.0f;
		const float kPi = 3.14159265f;
		for(size_t pIdx = 0; pIdx < hdParts3D.size(); pIdx++) {
			SnesHdParticles3DInfo& pi = *hdParts3D[pIdx];
			const bool on = pi.MatchesCondition();
			for(int v = 0; v < 2; v++) {
				auto& st = pi.Views[v];
				st.Active = false;
				if(!on || v >= (int)m7Views.size()) continue; // effet fige
				if(pi.Zone >= 0 && pi.Zone != v) continue;
				const SnesHdM7Zone& zn = m7Zones[m7Views[v]];

				// Camera "depliee" : on cumule ses deplacements (carte VRAM repliee sur 1024)
				if(!st.HaveCam) {
					st.HaveCam = true; st.CamWX = 0; st.CamWY = 0;
				} else {
					double dx = std::remainder(zn.Cx - st.LastCx, 1024.0), dy = std::remainder(zn.Cy - st.LastCy, 1024.0);
					if(std::abs(dx) < 128.0 && std::abs(dy) < 128.0) { st.CamWX += dx; st.CamWY += dy; } // sinon : teleportation
				}
				st.LastCx = zn.Cx; st.LastCy = zn.Cy;
				const float B = pi.BoxSize;
				st.CenterX = st.CamWX + zn.Fx * B * pi.BoxAhead;
				st.CenterY = st.CamWY + zn.Fy * B * pi.BoxAhead;
				st.Active = true;

				auto spawn = [&](bool anyHeight) {
					SnesHdParticle3D p;
					p.X = (float)(st.CenterX + (pi.Rand() - 0.5f) * B);
					p.Y = (float)(st.CenterY + (pi.Rand() - 0.5f) * B);
					float fall = pi.RandRange(pi.FallMin, pi.FallMax);
					p.Z = anyHeight ? pi.Rand() * pi.BoxHeight : (fall >= 0 ? pi.BoxHeight : 0.0f);
					float ang = pi.Rand() * 2.0f * kPi, dr = pi.RandRange(pi.DriftMin, pi.DriftMax);
					p.VX = std::cos(ang) * dr; p.VY = std::sin(ang) * dr; p.VZ = -fall;
					p.Life = pi.LifeMax > 0 ? std::max(0.05f, pi.RandRange(pi.LifeMin, pi.LifeMax)) : 0.0f;
					p.Age = (anyHeight && p.Life > 0) ? pi.Rand() * p.Life : 0.0f;
					p.Size = 1.0f + pi.SizeRandom * (pi.Rand() * 2.0f - 1.0f);
					p.Seed1 = pi.Rand() * 2.0f * kPi; p.Seed2 = pi.Rand() * 2.0f * kPi;
					st.Parts.push_back(p);
				};
				auto step = [&]() {
					st.Time += dt;
					if(pi.Rate > 0) {
						st.SpawnAcc += pi.Rate * dt;
						while(st.SpawnAcc >= 1.0f) { st.SpawnAcc -= 1.0f; if((int)st.Parts.size() < pi.MaxParticles) spawn(false); }
					} else {
						while((int)st.Parts.size() < pi.MaxParticles) spawn(false);
					}
					const float tw = 2.0f * kPi * pi.TurbulenceFreq;
					for(size_t k = 0; k < st.Parts.size();) {
						SnesHdParticle3D& p = st.Parts[k];
						bool dead = false;
						if(p.Life > 0) { p.Age += dt; dead = p.Age >= p.Life; }
						if(!dead) {
							p.VZ -= pi.Gravity * dt;
							float tx = 0, ty = 0;
							if(pi.Turbulence != 0.0f) {
								tx = pi.Turbulence * std::sin(tw * st.Time + p.Seed1);
								ty = pi.Turbulence * std::cos(tw * 0.73f * st.Time + p.Seed2);
							}
							p.EVX = p.VX + pi.WindX + tx; p.EVY = p.VY + pi.WindY + ty; // vitesse effective (stretch=)
							p.X += p.EVX * dt;
							p.Y += p.EVY * dt;
							p.Z += p.VZ * dt;
							if(p.Z <= 0.0f) {
								if(pi.GroundRespawn) p.Z += pi.BoxHeight; else dead = true;
							} else if(p.Z > pi.BoxHeight) {
								p.Z -= pi.BoxHeight;
							}
							// boite torique qui suit la camera
							double rx = p.X - st.CenterX; rx -= B * std::floor(rx / B + 0.5); p.X = (float)(st.CenterX + rx);
							double ry = p.Y - st.CenterY; ry -= B * std::floor(ry / B + 0.5); p.Y = (float)(st.CenterY + ry);
						}
						if(dead) { p = st.Parts.back(); st.Parts.pop_back(); continue; }
						k++;
					}
				};

				if(!st.Initialized) {
					st.Initialized = true;
					st.Parts.clear();
					pi.Rng ^= (uint32_t)(pIdx * 2 + v + 1) * 2654435761u;
					if(pi.Rate <= 0) {
						while((int)st.Parts.size() < pi.MaxParticles) spawn(true);
					} else {
						int steps = (int)std::min(pi.LifeMax > 0 ? pi.LifeMax * 60.0f : 300.0f, 600.0f);
						for(int s = 0; s < steps; s++) step();
					}
				}
				step();

				// Projection (sequentielle) -> liste de dessin triee par profondeur
				std::vector<P3Draw>& dl = p3Draws[pIdx * 2 + v];
				const float sc = (float)scale;
				const float texAspect = (pi.Texture && pi.Texture->Width > 0) ? (float)pi.Texture->Height / (float)pi.Texture->Width : 1.0f;
				for(const SnesHdParticle3D& p : st.Parts) {
					double u = p.X - st.CamWX + zn.Cx, w = p.Y - st.CamWY + zn.Cy;
					double sx, sy, ppt;
					if(!zn.Project(u, w, p.Z, sx, sy, ppt)) continue;
					double D = zn.DepthOf(u, w);
					if(D < 2.0) continue;
					float t = p.Life > 0 ? p.Age / p.Life : 0.0f;
					float a = pi.AlphaStart + (pi.AlphaEnd - pi.AlphaStart) * t;
					if(p.Life > 0) {
						if(pi.FadeIn > 0 && t < pi.FadeIn) a *= t / pi.FadeIn;
						if(pi.FadeOut > 0 && t > 1.0f - pi.FadeOut) a *= (1.0f - t) / pi.FadeOut;
					}
					if(pi.NearFade > 0 && D < pi.NearFade) a *= (float)(D / pi.NearFade);
					float r = (float)std::max(std::abs(p.X - st.CenterX), std::abs(p.Y - st.CenterY)) / (B * 0.5f);
					if(pi.FarFade > 0 && r > 1.0f - pi.FarFade) a *= std::max(0.0f, (1.0f - r) / pi.FarFade);
					float sizePx = p.Size * (pi.SizeStart + (pi.SizeEnd - pi.SizeStart) * t) * (float)ppt * sc;
					if(sizePx <= 0.0f) continue;
					if(sizePx < pi.MinPixelSize) { a *= sizePx / pi.MinPixelSize; sizePx = pi.MinPixelSize; }
					a *= pi.Alpha;
					if(a <= 0.003f) continue;
					auto lerpC = [&](int sh) {
						float c0 = (float)((pi.ColorStart >> sh) & 0xFF), c1 = (float)((pi.ColorEnd >> sh) & 0xFF);
						return (c0 + (c1 - c0) * t) / 255.0f;
					};
					P3Draw d;
					d.Cx = (float)((sx + dstX) * sc); d.Cy = (float)((sy + dstY) * sc);
					d.HalfW = sizePx * 0.5f; d.HalfH = d.HalfW * texAspect;
					d.A = std::min(a, 1.0f); d.R = lerpC(16); d.G = lerpC(8); d.B = lerpC(0); d.Depth = (float)D;
					d.GroundRow = (float)(sy + p.Z * ppt); // ligne d'ecran du point de sol sous la particule
					if(pi.Stretch > 0.0f) {
						// stretch= : trainee entre la position et la position - vitesse x stretch, projetees a l'ecran
						double tx2, ty2, tp2;
						const double tu = u - p.EVX * pi.Stretch, tw2 = w - p.EVY * pi.Stretch, th = std::max(0.0, (double)p.Z - p.VZ * pi.Stretch);
						if(zn.Project(tu, tw2, th, tx2, ty2, tp2)) {
							const float ddx = (float)((sx - tx2) * sc), ddy = (float)((sy - ty2) * sc);
							const float L = std::sqrt(ddx * ddx + ddy * ddy);
							if(L > 0.5f && L < 512.0f) {
								d.Ux = ddx / L; d.Uy = ddy / L; d.HalfL = L * 0.5f + d.HalfW;
								d.Cx -= ddx * 0.5f; d.Cy -= ddy * 0.5f;
							}
						}
					}
					dl.push_back(d);
				}
				std::sort(dl.begin(), dl.end(), [](const P3Draw& a, const P3Draw& b) { return a.Depth > b.Depth; });
			}
		}
	}

	// ====================================================================
	// <3DParticles> : OCCLUSION PAR LES SPRITES
	// Un sprite pose sur le sol Mode 7 : la ligne de ses pieds (bas des pixels opaques de son
	// groupe d'objets OAM qui se touchent) donne sa profondeur. Carte "ligne des pieds" par pixel HD :
	//  - sprites SD (sans tile HD) : remplie ici depuis le releve des pixels ;
	//  - sprites HD : ecrite par composeBand en dessinant leurs tiles (pixels alpha >= 128).
	// Au dessin, une particule dont le point de sol est plus haut a l'ecran (= plus loin) que les
	// pieds du sprite qui couvre ce pixel est cachee.
	// ====================================================================
	// ====================================================================
	// <m7relief> : PREPARATION (sequentielle) - relief de chaque case visible de la carte Mode 7
	// ====================================================================
	auto& hdReliefs = _framePack->M7Reliefs;
	std::vector<SnesHdM7ReliefInfo*> cellRelief;
	float reliefMaxH = 0.0f;
	if(!hdReliefs.empty() && !m7CellHash.empty() && !m7Views.empty()) {
		std::unordered_map<uint32_t, SnesHdM7ReliefInfo*> byHash;
		for(size_t c = 0; c < m7CellHash.size(); c++) {
			uint32_t h = m7CellHash[c];
			if(!h) continue;
			SnesHdM7ReliefInfo* rl = nullptr;
			auto itc = byHash.find(h);
			if(itc != byHash.end()) {
				rl = itc->second;
			} else {
				auto it = hdReliefs.find(h);
				if(it != hdReliefs.end()) {
					for(auto& cand : it->second) { if(cand->MatchesCondition()) { rl = cand.get(); break; } }
				}
				if(rl) { rl->Build(); reliefMaxH = std::max(reliefMaxH, rl->Height); }
				byHash[h] = rl;
			}
			if(!rl) continue;
			if(cellRelief.empty()) cellRelief.assign(128 * 128, nullptr);
			cellRelief[c] = rl;
		}
	}
	const bool reliefOn = !cellRelief.empty() && reliefMaxH > 0.0f;
	// Colonnes HD utiles par vue : chaque case a relief est projetee au sol (4 coins, copies repetees de la carte comprises) ;
	// une colonne ne parcourt que les lignes du sol couvertes par une case a relief (+2 lignes HD). Les autres colonnes sont sautees
	// (avant : toutes les colonnes x toutes les lignes x jusqu'a 16 points, ~30 ms/image cumules pour quelques pieces).
	std::vector<std::vector<int>> relColLo, relColHi; // par vue (indice de m7Views) : lignes HD [lo, hi] du sol a parcourir
	if(reliefOn) {
		std::vector<int> relCells;
		for(int c = 0; c < 128 * 128; c++) { if(cellRelief[(size_t)c]) relCells.push_back(c); }
		if(relCells.size() <= 4096) {
			const double scD = (double)scale;
			relColLo.resize(m7Views.size()); relColHi.resize(m7Views.size());
			for(size_t vw = 0; vw < m7Views.size(); vw++) {
				const SnesHdM7Zone& zr = m7Zones[m7Views[vw]];
				std::vector<int>& lo = relColLo[vw];
				std::vector<int>& hi = relColHi[vw];
				lo.assign(outWidth, INT32_MAX); hi.assign(outWidth, -1);
				const int nw = zr.LargeMap ? 0 : 1; // carte repetee : copies voisines
				for(int c : relCells) {
					for(int ku = -nw; ku <= nw; ku++) {
						for(int kv = -nw; kv <= nw; kv++) {
							const double u0 = (double)((c & 127) * 8 + ku * 1024), v0 = (double)((c >> 7) * 8 + kv * 1024);
							double mnx = 1e30, mxx = -1e30, mny = 1e30, mxy = -1e30;
							int ok = 0;
							for(int k = 0; k < 4; k++) {
								double sx, sy, ppt;
								if(!zr.Project(u0 + (k & 1) * 8.0, v0 + (k >> 1) * 8.0, 0.0, sx, sy, ppt)) continue;
								ok++;
								mnx = std::min(mnx, sx); mxx = std::max(mxx, sx); mny = std::min(mny, sy); mxy = std::max(mxy, sy);
							}
							if(ok == 0) continue;
							const double mx = ok < 4 ? 16.0 : 0.0, my = ok < 4 ? 4.0 : 0.0; // case coupee (horizon / derriere la camera) : marge
							const int hx0 = std::max(0, (int)std::floor((mnx - mx + (double)dstX) * scD) - 2);
							const int hx1 = std::min((int)outWidth - 1, (int)std::ceil((mxx + mx + (double)dstX) * scD) + 2);
							if(hx0 > hx1) continue;
							const int r0 = (int)std::floor((mny - my + (double)dstY) * scD) - 2;
							const int r1 = (int)std::ceil((mxy + my + (double)dstY) * scD) + 2;
							for(int hx = hx0; hx <= hx1; hx++) { lo[(size_t)hx] = std::min(lo[(size_t)hx], r0); hi[(size_t)hx] = std::max(hi[(size_t)hx], r1); }
						}
					}
				}
			}
		}
	}

	// ====================================================================
	// <m7billboard> : PREPARATION (sequentielle) - projection des panneaux de chaque vue
	// ====================================================================
	struct BBDraw { const SnesHdM7BillboardInfo* B; float Cx, Bottom, W, H, A, GroundRow, Depth; int Level; };
	auto& hdBillboards = _framePack->M7Billboards;
	std::vector<std::vector<BBDraw>> bbDraws(m7Views.size());
	bool bbOn = false;
	if(!hdBillboards.empty()) {
		for(size_t v = 0; v < m7Views.size(); v++) {
			const SnesHdM7Zone& zn = m7Zones[m7Views[v]];
			const uint32_t viewMap = m7Lines[zn.Y1].Img ? m7Lines[zn.Y1].Ref.M7MapHash : 0;
			std::vector<BBDraw>& dl = bbDraws[v];
			for(auto& ub : hdBillboards) {
				SnesHdM7BillboardInfo& bb = *ub;
				if(!SnesHdMapMatch(bb.AnyMap, bb.MapHashes, bb.MapHash, viewMap)) continue;
				if(!bb.MatchesCondition()) continue;
				bb.Build();
				if(bb.Mips.empty()) continue;
				auto place = [&](double u0, double v0) {
					// instance de la carte (repliee sur 1024) la plus proche de la camera
					double u = zn.LargeMap ? u0 : u0 + 1024.0 * std::round((zn.Cx - u0) / 1024.0);
					double w = zn.LargeMap ? v0 : v0 + 1024.0 * std::round((zn.Cy - v0) / 1024.0);
					double sx, sy, ppt;
					if(!zn.Project(u, w, bb.Elevation, sx, sy, ppt)) return;
					double D = zn.DepthOf(u, w);
					if(D < 4.0) return;
					float hPx = (float)(bb.Height * ppt * scale);
					if(hPx < 1.0f) return;
					float wPx = hPx * (float)bb.MipW[0] / (float)bb.MipH[0];
					float cx = (float)((sx + dstX) * scale);
					if(cx + wPx * 0.5f < 0 || cx - wPx * 0.5f > (float)outWidth) return;
					BBDraw d;
					d.B = &bb; d.Cx = cx; d.Bottom = (float)((sy + dstY) * scale); d.W = wPx; d.H = hPx;
					d.GroundRow = (float)(sy + bb.Elevation * ppt);
					// fondu pres de la ligne la plus lointaine (sinon le panneau "pop" a l'horizon)
					float fr = std::clamp((d.GroundRow - (float)zn.Y0) / 6.0f, 0.0f, 1.0f);
					d.A = bb.Alpha * fr;
					if(d.A <= 0.003f) return;
					d.Depth = (float)D;
					float ratio = (float)bb.MipH[0] / hPx;
					int lvl = ratio > 1.0f ? (int)std::floor(std::log2(ratio)) : 0;
					d.Level = std::clamp(lvl, 0, (int)bb.Mips.size() - 1);
					dl.push_back(d);
				};
				if(bb.OnTile) {
					if(m7CellHash.empty()) continue;
					for(size_t c = 0; c < m7CellHash.size(); c++) {
						if(m7CellHash[c] == bb.TileHash) place((double)((c % 128) * 8 + 4), (double)((c / 128) * 8 + 4));
					}
				} else {
					place(bb.X, bb.Y);
				}
			}
			std::sort(dl.begin(), dl.end(), [](const BBDraw& a, const BBDraw& b) { return a.Depth > b.Depth; });
			if(!dl.empty()) bbOn = true;
		}
	}


	// Position courante d'un <m7Effect> (trajet, flottement) ; base = (x, y) ou centre de la case (tile=)
	auto fxPos = [&](const SnesHdM7EffectInfo& fx, double baseU, double baseV, double& u, double& v, double& h) {
		u = baseU; v = baseV; h = fx.Elevation;
		if(!fx.HasMotion) return;
		const SnesHdM7ModelInfo& m = fx.Motion;
		const float t = (float)_framePack->ScreenInfo.FrameNumber / 60.0f + m.TimeOffset;
		if(m.Path.size() >= 2 && m.PathLen > 0) {
			float pu, pv, ph, du, dv;
			m.EvalPath(t, pu, pv, ph, du, dv);
			if(fx.OnTile) { u = baseU + pu; v = baseV + pv; } else { u = pu; v = pv; }
			h += ph;
		}
		if(m.BobAmp != 0) h += m.BobAmp * std::sin(6.2831853f * m.BobFreq * t);
	};

	// ====================================================================
	// <m7light> / <m7ambient> : PREPARATION (sequentielle) - lumieres visibles de chaque vue
	// ====================================================================
	struct LightDraw { float U, V, H, R2, InvR2, Cr, Cg, Cb; bool Add; int X0, X1, Y0, Y1; int Group = -1; float Self = 1.0f; };
	struct ViewLighting {
		float Ar = 1, Ag = 1, Ab = 1; bool Sky = true; bool AmbientOn = false; std::vector<LightDraw> Lights;
		// soleil des materiaux 3D (direction vers le soleil dans le repere de la carte u, v, haut)
		float Sx = 0, Sy = 0, Sz = 1, SunI = 0.5f, SunR = 255, SunG = 246, SunB = 232;
		void SetSun(float azDeg, float elDeg, float inten, uint32_t col) {
			const float az = azDeg * 0.01745329f, el = elDeg * 0.01745329f;
			Sx = std::cos(el) * std::cos(az); Sy = std::cos(el) * std::sin(az); Sz = std::sin(el);
			SunI = inten; SunR = (float)((col >> 16) & 0xFF); SunG = (float)((col >> 8) & 0xFF); SunB = (float)(col & 0xFF);
		}
	};
	std::vector<ViewLighting> viewLights(m7Views.size());
	for(ViewLighting& vl : viewLights) vl.SetSun(135.0f, 40.0f, 0.5f, 0xFFF6E8); // soleil par defaut (materiaux)
	bool lightsOn = false;
	auto& hdLights = _framePack->M7Lights;
	auto& hdAmbients = _framePack->M7Ambients;
	if((!hdLights.empty() || !hdAmbients.empty()) && !m7Views.empty()) {
		const float tSec = (float)_framePack->ScreenInfo.FrameNumber / 60.0f;
		for(size_t v = 0; v < m7Views.size(); v++) {
			const SnesHdM7Zone& zn = m7Zones[m7Views[v]];
			const uint32_t viewMap = m7Lines[zn.Y1].Img ? m7Lines[zn.Y1].Ref.M7MapHash : 0;
			ViewLighting& VL = viewLights[v];
			for(auto& ua : hdAmbients) {
				SnesHdM7AmbientInfo& am = *ua;
				if(!SnesHdMapMatch(am.AnyMap, am.MapHashes, am.MapHash, viewMap)) continue;
				if(!am.MatchesCondition()) continue;
				VL.Ar = ((am.Tint >> 16) & 0xFF) / 255.0f * am.Brightness;
				VL.Ag = ((am.Tint >> 8) & 0xFF) / 255.0f * am.Brightness;
				VL.Ab = (am.Tint & 0xFF) / 255.0f * am.Brightness;
				VL.Sky = am.Sky;
				if(am.SunSet) VL.SetSun(am.SunAz, am.SunEl, am.SunIntensity, am.SunColor);
				VL.AmbientOn = std::abs(VL.Ar - 1.0f) > 0.002f || std::abs(VL.Ag - 1.0f) > 0.002f || std::abs(VL.Ab - 1.0f) > 0.002f;
				break;
			}
			const int sc = (int)scale;
			const int zoneTopHD = (zn.Y0 + (int)dstY) * sc;
			const int areaTopHD = (zn.AreaY0 + (int)dstY) * sc, areaBotHD = (zn.AreaY1 + 1 + (int)dstY) * sc - 1;
			for(auto& ul : hdLights) {
				SnesHdM7LightInfo& lt = *ul;
				if(!SnesHdMapMatch(lt.AnyMap, lt.MapHashes, lt.MapHash, viewMap)) continue;
				if(!lt.MatchesCondition()) continue;
				auto addLight = [&](double u0, double v0, float seed) {
					float hL = lt.Height;
					if(lt.Follow && lt.Follow->HasMotion) {
						// lumiere automatique d'une flamme en mouvement : meme trajet, meme flottement
						double fu, fv, fh;
						fxPos(*lt.Follow, u0, v0, fu, fv, fh);
						u0 = fu; v0 = fv; hL = (float)fh + lt.Follow->SizeStart * 1.5f;
					}
					double u = zn.LargeMap ? u0 : u0 + 1024.0 * std::round((zn.Cx - u0) / 1024.0);
					double w = zn.LargeMap ? v0 : v0 + 1024.0 * std::round((zn.Cy - v0) / 1024.0);
					const double r = lt.Radius;
					// portee au sol vue par la camera : centre, point le plus proche / le plus loin, cotes
					const double px[5] = { u, u - zn.Fx * r, u + zn.Fx * r, u - zn.Rx * r, u + zn.Rx * r };
					const double py[5] = { w, w - zn.Fy * r, w + zn.Fy * r, w - zn.Ry * r, w + zn.Ry * r };
					bool okP[5]; int nOk = 0;
					float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, pptMax = 0;
					for(int k = 0; k < 5; k++) {
						double sx, sy, ppt;
						okP[k] = zn.Project(px[k], py[k], 0.0, sx, sy, ppt) && zn.DepthOf(px[k], py[k]) > 1.0;
						if(!okP[k]) continue;
						nOk++;
						float hx = (float)((sx + dstX) * scale), hy = (float)((sy + dstY) * scale);
						x0 = std::min(x0, hx); x1 = std::max(x1, hx); y0 = std::min(y0, hy); y1 = std::max(y1, hy);
						pptMax = std::max(pptMax, (float)ppt);
					}
					if(nOk == 0) return; // entierement au-dela de l'horizon ou derriere la camera
					if(!okP[1]) { x0 = 0; x1 = (float)outWidth - 1; y1 = (float)areaBotHD; } // le bord proche sort de la vue
					if(!okP[2]) y0 = (float)zoneTopHD;                                         // le bord lointain passe l'horizon
					const float m = (float)(r * pptMax * scale);
					LightDraw d;
					d.X0 = std::max(0, (int)std::floor(x0 - m)); d.X1 = std::min((int)outWidth - 1, (int)std::ceil(x1 + m));
					d.Y0 = std::max(zoneTopHD, (int)std::floor(y0 - 2)); d.Y1 = std::min(areaBotHD, (int)std::ceil(y1 + 2));
					if(d.X0 > d.X1 || d.Y0 > d.Y1) return;
					float flick = 1.0f;
					if(lt.Flicker > 0) {
						float n = 0.6f * std::sin(tSec * lt.FlickerSpeed + seed) + 0.4f * std::sin(tSec * lt.FlickerSpeed * 2.31f + seed * 1.7f);
						flick = 1.0f - lt.Flicker * (0.5f + 0.5f * n);
					}
					const float k = lt.Intensity * flick / 255.0f;
					d.U = (float)u; d.V = (float)w; d.H = hL;
					d.R2 = (float)(r * r); d.InvR2 = 1.0f / d.R2;
					d.Cr = ((lt.Color >> 16) & 0xFF) * k; d.Cg = ((lt.Color >> 8) & 0xFF) * k; d.Cb = (lt.Color & 0xFF) * k;
					if(lt.Shadow) { // ombre : retire (1 - couleur) ; noir = ombre neutre, bleu = ombre teintee de bleu
						d.Cr = -(255 - ((lt.Color >> 16) & 0xFF)) * k; d.Cg = -(255 - ((lt.Color >> 8) & 0xFF)) * k; d.Cb = -(255 - (lt.Color & 0xFF)) * k;
					}
					d.Add = lt.Additive;
					VL.Lights.push_back(d);
				};
				if(lt.OnTile && !lt.TileHashes.empty()) {
					if(m7CellHash.empty()) continue;
					std::vector<std::pair<double, double>> blocks;
					SnesHdM7TileBlocks(m7CellHash, lt.TileHashes, lt.TileBlock, blocks);
					for(const auto& bc : blocks) addLight(bc.first + lt.Dx, bc.second + lt.Dy, (float)(bc.first * 0.13 + bc.second * 0.29));
				} else if(lt.OnTile) {
					if(m7CellHash.empty()) continue;
					for(size_t c = 0; c < m7CellHash.size(); c++) {
						if(m7CellHash[c] == lt.TileHash) addLight((double)((c % 128) * 8 + 4) + lt.Dx, (double)((c / 128) * 8 + 4) + lt.Dy, (float)c * 0.37f);
					}
				} else {
					addLight(lt.X, lt.Y, lt.X * 0.13f + lt.Y * 0.07f);
				}
			}
			(void)areaTopHD;
			if(VL.AmbientOn || !VL.Lights.empty()) lightsOn = true;
		}
	}
	// ====================================================================
	// <SpriteLight> : lumiere 3D attachee a une tile de sprite (explosion, impact, tir laser...)
	// Ici : y a-t-il une tile concernee a l'ecran ? (la position 3D est calculee apres la carte des sprites)
	// ====================================================================
	std::vector<const SnesHdSpriteLightInfo*> sprLightRules;
	bool sprLightCand = false;
	if(!_framePack->SpriteLights.empty() && !m7Views.empty()) {
		for(auto& ur : _framePack->SpriteLights) { if(ur->MatchesCondition()) sprLightRules.push_back(ur.get()); }
		for(const auto& item : tilesToExpand) {
			if(sprLightCand) break;
			if(item.oamIndex >= 128 || !item.Tile) continue;
			for(const SnesHdSpriteLightInfo* R : sprLightRules) { if(R->Matches(item.Tile)) { sprLightCand = true; break; } }
		}
		if(sprLightCand) lightsOn = true;
	}
	if(matOn && !m7Views.empty()) lightsOn = true; // materiaux 3D : la passe d'eclairage applique le soleil et le relief
	// self < 1 : il faut savoir quel groupe de sprites a dessine chaque pixel (masque HD, groupe + 1)
	bool slSelfOn = false;
	if(sprLightCand) for(const SnesHdSpriteLightInfo* R : sprLightRules) if(R->SelfLight < 0.999f || R->Glow > 0 || R->Halo > 0) slSelfOn = true;
	static std::vector<uint16_t> s_slGroup; // groupe de sprites + 1 (0 = aucun)
	if(slSelfOn) s_slGroup.assign((size_t)outWidth * hdHeight, 0);
	// ====================================================================
	// <m7Effect> fog / magicfog / clouds / flare : PREPARATION par vue (passes sur l'image finale)
	// ====================================================================
	struct AtmoFx { const SnesHdM7EffectInfo* Fx; double Cu, Cv; };
	struct FlareFx { SnesHdM7EffectInfo* Fx; int Key; float Sx, Sy, GroundRow; bool Visible; };
	auto& hdEffectsA = _framePack->M7Effects;
	std::vector<std::vector<AtmoFx>> atmoLists(m7Views.size());
	std::vector<std::vector<FlareFx>> flareLists(m7Views.size());
	bool atmoOn = false, flareOn = false;
	if(!hdEffectsA.empty() && !m7Views.empty()) {
		for(size_t v = 0; v < m7Views.size(); v++) {
			const SnesHdM7Zone& zn = m7Zones[m7Views[v]];
			const uint32_t viewMap = m7Lines[zn.Y1].Img ? m7Lines[zn.Y1].Ref.M7MapHash : 0;
			for(auto& ufx : hdEffectsA) {
				SnesHdM7EffectInfo& fx = *ufx;
				if(fx.Type < 2) continue;
				if(!SnesHdMapMatch(fx.AnyMap, fx.MapHashes, fx.MapHash, viewMap)) continue;
				if(!fx.MatchesCondition()) continue;
				auto addAt = [&](int key, double bu, double bv) {
					double u, w, h;
					fxPos(fx, bu, bv, u, w, h);
					u = zn.LargeMap ? u : u + 1024.0 * std::round((zn.Cx - u) / 1024.0);
					w = zn.LargeMap ? w : w + 1024.0 * std::round((zn.Cy - w) / 1024.0);
					if(fx.Type == 4) {
						FlareFx fl; fl.Fx = &fx; fl.Key = key; fl.Visible = false; fl.GroundRow = -1;
						if(fx.Sun) {
							// soleil a l'infini : projection directe avec le stenope de la vue
							const double az = fx.SunAz * 0.01745329, el = fx.SunEl * 0.01745329;
							const double dx = std::cos(az), dy = std::sin(az);
							const double dF = dx * zn.Fx + dy * zn.Fy;
							if(dF > 0.05) {
								const double sx = zn.AxisX + (dx * zn.Rx + dy * zn.Ry) / dF * zn.Focal;
								const double sy = zn.Horizon - std::tan(el) / dF * zn.Focal;
								fl.Sx = (float)((sx + dstX) * scale); fl.Sy = (float)((sy + dstY) * scale);
								fl.Visible = true;
							}
						} else {
							double sx, sy, ppt;
							if(zn.Project(u, w, h, sx, sy, ppt) && zn.DepthOf(u, w) > 2.0) {
								fl.Sx = (float)((sx + dstX) * scale); fl.Sy = (float)((sy + dstY) * scale);
								fl.GroundRow = (float)(sy + h * ppt);
								fl.Visible = true;
							}
						}
						flareLists[v].push_back(fl); // meme invisible : sa visibilite lissee redescend
						flareOn = true;
					} else {
						atmoLists[v].push_back({ &fx, u, w });
						atmoOn = true;
					}
				};
				if(fx.OnTile) {
					if(m7CellHash.empty()) continue;
					for(size_t c = 0; c < m7CellHash.size(); c++) {
						if(m7CellHash[c] == fx.TileHash) addAt((int)c, (double)((c % 128) * 8 + 4) + fx.Dx, (double)((c / 128) * 8 + 4) + fx.Dy);
					}
				} else {
					addAt(-1, fx.X, fx.Y);
				}
			}
		}
	}
	const bool fxPostOn = atmoOn || flareOn;

	// masque HD "pas d'eclairage / pas d'effet d'ecran" (HUD, sprites hors du sol, <NoLightFXOnSprite>)
	const bool maskOn = lightsOn || fxPostOn;
	// <NoLightFXOnSprite> : regles actives cette frame (utilisees pendant la composition)
	bool noLightAll = false;
	std::vector<const SnesHdNoLightRule*> noLight;
	if(maskOn) {
		for(auto& ur : _framePack->NoLightRules) {
			if(!ur->MatchesCondition()) continue;
			if(ur->AllSprites) noLightAll = true; else noLight.push_back(ur.get());
		}
	}
	auto noLightTile = [&](const SnesHdPackTileInfo* t) -> bool {
		if(noLightAll) return true;
		if(noLight.empty() || !t) return false;
		for(const SnesHdNoLightRule* r : noLight) {
			if(t->MemoryHash != r->Hash) continue;
			if(r->AnyPalette || t->PaletteHash == 0xFFFFFFFF || t->PaletteHash == r->Palette) return true;
		}
		return false;
	};
	// <FrontOf3D> : tiles / sprites gardes devant le relief, les panneaux, les modeles et les effets.
	// On leur donne une "ligne des pieds" tres basse (kFront) : tout objet 3D les considere plus proches.
	const float kFront = 1.0e7f;
	bool frontAll = false, frontHud = false;
	std::vector<const SnesHdNoLightRule*> frontRules;
	for(auto& ur : _framePack->FrontOf3DRules) {
		if(!ur->MatchesCondition()) continue;
		if(ur->AllSprites) frontAll = true; else if(ur->OffGround) frontHud = true; else frontRules.push_back(ur.get());
	}
	auto frontTile = [&](const SnesHdPackTileInfo* t) -> bool {
		if(frontRules.empty() || !t) return false;
		for(const SnesHdNoLightRule* r : frontRules) {
			if(t->MemoryHash != r->Hash) continue;
			if(r->AnyPalette || t->PaletteHash == 0xFFFFFFFF || t->PaletteHash == r->Palette) return true;
		}
		return false;
	};
	// <NoLiquidReflect> : tiles qui ne se refletent pas dans le liquide (Lakitu en l'air, piece qui s'envole...)
	std::vector<const SnesHdNoLightRule*> noReflRules;
	if(liqOn) for(auto& ur : _framePack->NoReflectRules) if(ur->MatchesCondition()) noReflRules.push_back(ur.get());
	const bool noReflOn = !noReflRules.empty();
	auto noReflTile = [&](const SnesHdPackTileInfo* t) -> bool {
		if(!t) return false;
		for(const SnesHdNoLightRule* r : noReflRules) {
			if(t->MemoryHash != r->Hash) continue;
			if(r->AnyPalette || t->PaletteHash == 0xFFFFFFFF || t->PaletteHash == r->Palette) return true;
		}
		return false;
	};
	static std::vector<uint8_t> s_noRefl;
	if(noReflOn) s_noRefl.assign((size_t)outWidth * hdHeight, 0);
	// Masque HD "pas d'eclairage" : pixels REELLEMENT dessines par un sprite hors du sol (HUD...) ou exclu
	static std::vector<uint8_t> s_noLight;
	if(maskOn) s_noLight.assign((size_t)outWidth * hdHeight, 0);

	// ====================================================================
	// <m7Effect> (flame, smoke) : SIMULATION + PROJECTION (sequentielle)
	// Emetteurs ponctuels ; chaque emetteur (ou chaque case pour tile=) garde ses particules,
	// en coordonnees relatives a lui. Un emetteur visible dans 2 vues n'avance qu'une fois par frame.
	// ====================================================================
	struct FxDraw { float Cx, Cy, HalfW, HalfH, A, R, G, B, Depth, GroundRow; bool Add; const SnesHdPackBitmapInfo* Tex; };
	auto& hdEffects = _framePack->M7Effects;
	std::vector<std::vector<FxDraw>> fxDraws(m7Views.size());
	bool fxOn = false;
	if(!hdEffects.empty() && !m7Views.empty()) {
		const uint32_t frameNo = _framePack->ScreenInfo.FrameNumber;
		const float dt = 1.0f / 60.0f;
		for(size_t v = 0; v < m7Views.size(); v++) {
			const SnesHdM7Zone& zn = m7Zones[m7Views[v]];
			const uint32_t viewMap = m7Lines[zn.Y1].Img ? m7Lines[zn.Y1].Ref.M7MapHash : 0;
			std::vector<FxDraw>& dl = fxDraws[v];
			for(auto& ufx : hdEffects) {
				SnesHdM7EffectInfo& fx = *ufx;
				if(fx.Type >= 2) continue; // fog, magicfog, flare, clouds : passes d'ecran plus bas
				if(!SnesHdMapMatch(fx.AnyMap, fx.MapHashes, fx.MapHash, viewMap)) continue;
				if(!fx.MatchesCondition()) continue;
				const SnesHdPackBitmapInfo* tex = (fx.Texture && !fx.Texture->PixelData.empty() && fx.Texture->Width > 0) ? fx.Texture : nullptr;
				const float texAspect = tex ? (float)tex->Height / (float)tex->Width : 1.0f;
				auto emit = [&](int key, double u0, double v0) {
					// reference R (case, ou debut du trajet si x/y non utilises) ; les particules restent
					// dans le monde, relatives a R : l'emetteur se deplace, la trainee reste derriere lui
					if(!fx.OnTile && fx.HasMotion && fx.Motion.Path.size() >= 2) { u0 = fx.Motion.Path[0][0]; v0 = fx.Motion.Path[0][1]; }
					double pu, pv, ph;
					fxPos(fx, fx.OnTile ? u0 : fx.X, fx.OnTile ? v0 : fx.Y, pu, pv, ph);
					const float offU = (float)(pu - u0), offV = (float)(pv - v0), offH = (float)(ph - fx.Elevation);
					const double U0 = zn.LargeMap ? u0 : u0 + 1024.0 * std::round((zn.Cx - u0) / 1024.0);
					const double V0 = zn.LargeMap ? v0 : v0 + 1024.0 * std::round((zn.Cy - v0) / 1024.0);
					// emetteur hors de vue (au-dela de l'horizon / derriere la camera) : ni simule ni dessine
					double sx0, sy0, ppt0;
					if(!zn.Project(U0 + offU, V0 + offV, ph, sx0, sy0, ppt0) && !zn.Project(U0 + offU, V0 + offV, ph + 32.0, sx0, sy0, ppt0)) return;
					SnesHdM7EffectInfo::Emitter& e = fx.Emitters[key];
					if(!e.Initialized) {
						e.Initialized = true;
						e.Rng ^= (uint32_t)(key + 7) * 2654435761u;
						int steps = (int)std::min(fx.LifeMax * 60.0f, 600.0f); // deja allume
						for(int s = 0; s < steps; s++) fx.Step(e, dt, offU, offV, offH);
						e.LastFrame = frameNo;
					}
					if(e.LastFrame != frameNo) { fx.Step(e, dt, offU, offV, offH); e.LastFrame = frameNo; }
					for(const SnesHdFxParticle& p : e.Parts) {
						const double u = U0 + p.Du, w = V0 + p.Dv, h = fx.Elevation + p.H;
						double sx, sy, ppt;
						if(!zn.Project(u, w, h, sx, sy, ppt)) continue;
						const double D = zn.DepthOf(u, w);
						if(D < 2.0) continue;
						const float t = p.Age / p.Life;
						float a = fx.AlphaStart + (fx.AlphaEnd - fx.AlphaStart) * t;
						if(fx.FadeIn > 0 && t < fx.FadeIn) a *= t / fx.FadeIn;
						if(fx.NearFade > 0 && D < fx.NearFade) a *= (float)(D / fx.NearFade);
						float sizePx = p.Size * (fx.SizeStart + (fx.SizeEnd - fx.SizeStart) * t) * (float)ppt * (float)scale;
						if(sizePx <= 0) continue;
						if(sizePx < fx.MinPixelSize) { a *= sizePx / fx.MinPixelSize; sizePx = fx.MinPixelSize; }
						if(a <= 0.003f) continue;
						// couleur sur 3 etapes : debut -> milieu -> fin de vie
						const uint32_t ca = t < 0.5f ? fx.Color0 : fx.Color1, cb = t < 0.5f ? fx.Color1 : fx.Color2;
						const float f = t < 0.5f ? t * 2.0f : (t - 0.5f) * 2.0f;
						auto lc = [&](int sh) { float x0 = (float)((ca >> sh) & 0xFF), x1 = (float)((cb >> sh) & 0xFF); return (x0 + (x1 - x0) * f) / 255.0f; };
						FxDraw d;
						d.Cx = (float)((sx + dstX) * scale); d.Cy = (float)((sy + dstY) * scale);
						d.HalfW = sizePx * 0.5f; d.HalfH = d.HalfW * texAspect;
						d.A = std::min(a, 1.0f); d.R = lc(16); d.G = lc(8); d.B = lc(0);
						d.Depth = (float)D; d.GroundRow = (float)(sy + h * ppt);
						d.Add = fx.Additive; d.Tex = tex;
						dl.push_back(d);
					}
				};
				if(fx.OnTile) {
					if(m7CellHash.empty()) continue;
					for(size_t c = 0; c < m7CellHash.size(); c++) {
						if(m7CellHash[c] == fx.TileHash) emit((int)c, (double)((c % 128) * 8 + 4) + fx.Dx, (double)((c / 128) * 8 + 4) + fx.Dy);
					}
				} else {
					emit(-1, fx.X, fx.Y);
				}
			}
			std::sort(dl.begin(), dl.end(), [](const FxDraw& a, const FxDraw& b) { return a.Depth > b.Depth; });
			if(!dl.empty()) fxOn = true;
		}
	}

	static std::vector<float> s_sprRow;
	bool p3Occlusion = reliefOn || bbOn || mdOn || lightsOn || fxOn || fxPostOn || liqOn; // carte des sprites utile aussi au relief, aux panneaux, aux modeles et aux lumieres
	for(auto& dl : p3Draws) { if(!dl.empty()) { p3Occlusion = true; break; } }
	// Identifiant de sprite = numero OAM + 128 x bande d'ecran (vue Mode 7 qui contient la ligne).
	// Super Mario Kart recharge l'OAM en milieu d'image : la meme entree sert a un sprite de la vue du haut
	// ET a un sprite de la carte du bas. Sans la bande, les deux etaient fusionnes (pieds pris dans l'autre vue).
	const int sprBands = (int)m7Views.size() + 1;
	const int sprIds = 128 * sprBands;
	std::vector<int> sprRowBand(cropHeight, sprBands - 1);
	for(size_t v = 0; v < m7Views.size(); v++) {
		const SnesHdM7Zone& zn = m7Zones[m7Views[v]];
		for(int y = std::max(0, zn.AreaY0); y <= zn.AreaY1 && y < (int)cropHeight; y++) sprRowBand[y] = (int)v;
	}
	auto sprId = [&](int oam, int y) -> int { return sprRowBand[std::clamp(y, 0, (int)cropHeight - 1)] * 128 + oam; };
	// tile HD de sprite : bande de sa ligne centrale (startY est en coordonnees de sortie)
	auto itemSprId = [&](const ExpandedTile& it) -> int { return sprId(it.oamIndex, it.startY - (int)dstY + (it.Tile ? (int)it.Tile->Height / 2 : 4)); };
	std::vector<float> sprGroupRow(sprIds, -1.0f);
	std::vector<int> sprGroupRoot(sprIds); // groupe (sprites qui se touchent) de chaque sprite
	for(int i = 0; i < sprIds; i++) sprGroupRoot[i] = i;
	if(p3Occlusion) {
		std::vector<int> parent(sprIds);
		for(int i = 0; i < sprIds; i++) parent[i] = i;
		auto findRoot = [&](int a) { while(parent[a] != a) { parent[a] = parent[parent[a]]; a = parent[a]; } return a; };
		std::vector<int> bottom(sprIds, -1);
		std::vector<int> sprMinX(sprIds, 1 << 20), sprMaxX(sprIds, -1); // <m7world> : largeur des groupes (ombres des sprites)
		std::vector<uint8_t> sprFront(sprIds, 0);
		const uint32_t fw = _baseFrameInfo.Width;
		auto opaqueOam = [&](uint32_t x, uint32_t y) -> int {
			const SnesHdPixelData& px = hdBuffer[(y + srcY) * fw + x + srcX];
			return (px.IsSprite && px.OamIndex < 128 && px.BaseColor != 0) ? sprId((int)px.OamIndex, (int)y) : -1;
		};
		for(uint32_t y = 0; y < cropHeight; y++) {
			for(uint32_t x = 0; x < cropWidth; x++) {
				int o = opaqueOam(x, y);
				if(o < 0) continue;
				bottom[o] = std::max(bottom[o], (int)y + 1);
				sprMinX[o] = std::min(sprMinX[o], (int)x); sprMaxX[o] = std::max(sprMaxX[o], (int)x);
				if(!sprFront[o] && frontTile(hdBuffer[(y + srcY) * fw + x + srcX].Tile)) sprFront[o] = 1;
				if(x + 1 < cropWidth) { int o2 = opaqueOam(x + 1, y); if(o2 >= 0 && o2 != o) parent[findRoot(o2)] = findRoot(o); }
				if(y + 1 < cropHeight) { int o2 = opaqueOam(x, y + 1); if(o2 >= 0 && o2 != o) parent[findRoot(o2)] = findRoot(o); }
			}
		}
		// sprites HD dessines depuis la file de la frame (superpositions de 3 sprites ou plus, mini-carte de Mario Kart) : un sprite
		// entierement recouvert dans le tampon principal (pixels transparents d'une tile HD de devant) n'y a aucun pixel -> pas de
		// ligne des pieds, et un modele 3D (<m7world>) passait devant lui. Le rectangle de ses tiles HD donne ses pieds.
		for(const ExpandedTile& it : tilesToExpand) {
			if(!it.Tile || it.oamIndex >= 128) continue;
			const int th = it.Tile->Height > 0 ? (int)it.Tile->Height : 8, tw = it.Tile->Width > 0 ? (int)it.Tile->Width : 8;
			const int yb = it.startY - (int)dstY + th, xa = it.startX - (int)dstX;
			if(yb <= 0 || yb > (int)cropHeight + th) continue;
			const int o = itemSprId(it);
			if(o < 0 || o >= sprIds) continue;
			bottom[o] = std::max(bottom[o], std::min(yb, (int)cropHeight));
			sprMinX[o] = std::min(sprMinX[o], std::max(0, xa)); sprMaxX[o] = std::max(sprMaxX[o], std::min((int)cropWidth - 1, xa + tw - 1));
			if(!sprFront[o] && frontTile(it.Tile)) sprFront[o] = 1;
		}
		std::vector<int> groupBottom(sprIds, -1);
		for(int i = 0; i < sprIds; i++) {
			if(bottom[i] >= 0) { int r = findRoot(i); groupBottom[r] = std::max(groupBottom[r], bottom[i]); }
		}
		for(int i = 0; i < sprIds; i++) {
			if(bottom[i] < 0) continue;
			int feet = groupBottom[findRoot(i)];
			sprGroupRoot[i] = findRoot(i);
			// seuls les sprites dont les pieds sont sur le sol d'une vue cachent quelque chose
			for(int v : m7Views) {
				const SnesHdM7Zone& zn = m7Zones[v];
				if(feet > zn.Y0 + 1 && feet <= zn.Y1 + 1) { sprGroupRow[i] = (float)feet; break; }
			}
		}
		// <m7world> : ombres douces des sprites poses au sol (hors <FrontOf3D>), pour l'image suivante. Un groupe de sprites qui se
		// touchent (plusieurs karts serres) donnait UNE grande ombre au centre du groupe, qui apparaissait / disparaissait selon que
		// les karts se touchaient. Maintenant : dans chaque groupe, une entree OAM est un « pied » si aucune autre entree du groupe
		// n'est juste en dessous d'elle (la tete d'un pilote a son kart dessous) ; les pieds voisins (meme ligne a 3 pres, colonnes qui
		// se touchent) forment une ombre : une par kart.
		{
			std::vector<std::vector<int>> members(sprIds);
			for(int i = 0; i < sprIds; i++) { if(bottom[i] >= 0 && sprMaxX[i] >= 0) members[findRoot(i)].push_back(i); }
			s_m7Lit[0].Feet.clear(); s_m7Lit[1].Feet.clear();
			struct FootC { int X0, X1, B; };
			for(int r = 0; r < sprIds && !frontAll; r++) {
				const std::vector<int>& mem = members[r];
				if(mem.empty() || sprGroupRow[r] < 0.0f) continue;
				bool front = false;
				for(int o : mem) { if(sprFront[o]) { front = true; break; } }
				if(front) continue;
				std::vector<FootC> cl;
				for(int o : mem) {
					bool foot = true;
					for(int q : mem) {
						if(q == o || bottom[q] <= bottom[o] + 2) continue;
						if(sprMinX[q] <= sprMaxX[o] - 2 && sprMaxX[q] >= sprMinX[o] + 2) { foot = false; break; } // une entree dessous
					}
					if(!foot) continue;
					bool merged = false;
					for(FootC& c : cl) {
						if(std::abs(c.B - bottom[o]) <= 3 && sprMinX[o] <= c.X1 + 2 && sprMaxX[o] >= c.X0 - 2) {
							c.X0 = std::min(c.X0, sprMinX[o]); c.X1 = std::max(c.X1, sprMaxX[o]); c.B = std::max(c.B, bottom[o]); merged = true; break;
						}
					}
					if(!merged) cl.push_back({ sprMinX[o], sprMaxX[o], bottom[o] });
				}
				for(const FootC& c : cl) {
					for(size_t v = 0; v < m7Views.size() && v < 2; v++) {
						const SnesHdM7Zone& zn = m7Zones[m7Views[v]];
						if(c.B > zn.Y0 + 1 && c.B <= zn.Y1 + 1) {
							std::vector<float>& ft = s_m7Lit[v].Feet;
							if(ft.size() < 96) { ft.push_back((float)(c.X0 + c.X1 + 1) * 0.5f); ft.push_back((float)c.B); ft.push_back((float)(c.X1 - c.X0 + 1) * 0.5f); }
							break;
						}
					}
				}
			}
		}
		s_sprRow.assign((size_t)outWidth * hdHeight, -1.0f);
		// <m7tiles> au sol (floor=off) : ligne des pieds = leur propre ligne
		if(m7TileMarks && s_m7TileMask.size() == (size_t)outWidth * hdHeight) {
			for(uint32_t yy = 0; yy < hdHeight; yy++) {
				const uint8_t* mk = &s_m7TileMask[(size_t)yy * outWidth];
				const float row = (float)yy / (float)scale - (float)dstY + 0.5f;
				for(uint32_t xx = 0; xx < outWidth; xx++) { if(mk[xx]) s_sprRow[(size_t)yy * outWidth + xx] = row; }
			}
		}
		for(uint32_t y = 0; y < cropHeight; y++) {
			for(uint32_t x = 0; x < cropWidth; x++) {
				const SnesHdPixelData& px = hdBuffer[(y + srcY) * fw + x + srcX];
				if(!px.IsSprite || px.OamIndex >= 128 || px.Tile != nullptr || px.BaseColor == 0) continue;
				const int sid = sprId((int)px.OamIndex, (int)y);
				float r = sprGroupRow[sid];
				if(maskOn && (r < 0 || noLightAll)) {
					for(uint32_t sy2 = 0; sy2 < scale; sy2++) {
						uint32_t hy = (y + dstY) * scale + sy2;
						if(hy >= hdHeight) break;
						for(uint32_t sx2 = 0; sx2 < scale; sx2++) {
							uint32_t hx = (x + dstX) * scale + sx2;
							if(hx < outWidth) s_noLight[(size_t)hy * outWidth + hx] = 1;
						}
					}
				}
				if(slSelfOn) {
					for(uint32_t sy2 = 0; sy2 < scale; sy2++) {
						uint32_t hy = (y + dstY) * scale + sy2;
						if(hy >= hdHeight) break;
						for(uint32_t sx2 = 0; sx2 < scale; sx2++) {
							uint32_t hx = (x + dstX) * scale + sx2;
							if(hx < outWidth) s_slGroup[(size_t)hy * outWidth + hx] = (uint16_t)(sid + 1);
						}
					}
				}
				if(frontAll || (frontHud && r < 0)) r = kFront; // <FrontOf3D>
				if(r < 0) continue;
				for(uint32_t sy2 = 0; sy2 < scale; sy2++) {
					uint32_t hy = (y + dstY) * scale + sy2;
					if(hy >= hdHeight) break;
					for(uint32_t sx2 = 0; sx2 < scale; sx2++) {
						uint32_t hx = (x + dstX) * scale + sx2;
						if(hx < outWidth) s_sprRow[(size_t)hy * outWidth + hx] = r;
					}
				}
			}
		}
	}

	// ====================================================================
	// <SpriteLight> : POSITION 3D des lumieres de sprites (un point par groupe de sprites et par regle)
	// x = centre des tiles concernees, sol = ligne des pieds du groupe (point de la carte sous lui),
	// hauteur = hauteur du centre des tiles au-dessus du sol (auto) ou height=.
	// ====================================================================
	// <m7CameraDebug> : cadres autour des tiles reconnues + repere de chaque lumiere de sprite
	struct SlDebugBox { int X0, Y0, X1, Y1, Key; };
	struct SlDebugLight { int View; float U, V, H; uint32_t Color; };
	std::vector<SlDebugBox> slDbgBoxes;
	std::vector<SlDebugLight> slDbgLights;
	std::unordered_set<int> slLitKeys;
	std::vector<int> slRep(sprIds, -1); // self < 1 / glow : groupe de lumiere de chaque sprite (pixels du porteur)
	struct SlGlow { int Group; int X0, Y0, X1, Y1; float R, G, B, Glow, HaloPx; }; // rectangle en pixels HD
	std::vector<SlGlow> slGlows;
	if(sprLightCand) {
		const float tSec = (float)_framePack->ScreenInfo.FrameNumber / 60.0f;
		// Groupes PROPRES aux tiles reconnues : seules les tiles de la regle comptent (un champignon qui touche
		// Lakitu ou un kart n'est plus fusionne avec eux). Tiles du meme sprite, ou qui se touchent = une lumiere.
		// Pieds = bas des tiles reconnues (et non du groupe de sprites, qui peut contenir d'autres objets).
		struct SlTile { int Ri, Id, X0, Y0, X1, Y1; }; // rectangle en pixels SNES de la vue (inclus)
		std::vector<SlTile> slTiles;
		for(const auto& item : tilesToExpand) {
			if(item.oamIndex >= 128 || !item.Tile) continue;
			for(size_t ri = 0; ri < sprLightRules.size(); ri++) {
				if(!sprLightRules[ri]->Matches(item.Tile)) continue;
				const int x0 = item.startX - (int)dstX, y0 = item.startY - (int)dstY;
				slTiles.push_back({ (int)ri, itemSprId(item), x0, y0, x0 + (int)item.Tile->Width - 1, y0 + (int)item.Tile->Height - 1 });
			}
		}
		std::vector<int> slPar(slTiles.size());
		for(size_t i = 0; i < slTiles.size(); i++) slPar[i] = (int)i;
		auto slFind = [&](int a) { while(slPar[a] != a) { slPar[a] = slPar[slPar[a]]; a = slPar[a]; } return a; };
		for(size_t i = 0; i < slTiles.size(); i++) {
			for(size_t j = i + 1; j < slTiles.size(); j++) {
				const SlTile& A = slTiles[i]; const SlTile& Bt = slTiles[j];
				// meme regle, ou meme bloc <SpriteLight>{ } (chaque <tile> du bloc est une regle : les moities
				// d'un meme champignon ont des hashs differents)
				const int bA = sprLightRules[A.Ri]->BlockId, bB = sprLightRules[Bt.Ri]->BlockId;
				if(!(A.Ri == Bt.Ri || (bA >= 0 && bA == bB)) || A.Id / 128 != Bt.Id / 128) continue;
				// meme sprite, ou a moins d'une tile (8 px) : SMK dessine parfois un objet en morceaux un peu ecartes
				const int G = 8;
				const bool touch = A.Id == Bt.Id || (A.X0 <= Bt.X1 + G && Bt.X0 <= A.X1 + G && A.Y0 <= Bt.Y1 + G && Bt.Y0 <= A.Y1 + G);
				if(touch) slPar[slFind((int)j)] = slFind((int)i);
			}
		}
		struct SlAcc { double Sx = 0, Sy = 0; int N = 0; int Band = 0; int Feet = -1; int X0 = 1 << 30, Y0 = 1 << 30, X1 = -(1 << 30), Y1 = -(1 << 30); };
		std::unordered_map<int, SlAcc> acc; // (tile representative + 1) x 1024 + regle
		for(size_t i = 0; i < slTiles.size(); i++) {
			const SlTile& t = slTiles[i];
			const int root = slFind((int)i);
			const int key = (root + 1) * 1024 + slTiles[root].Ri; // regle du representant (memes reglages dans un bloc)
			SlAcc& a = acc[key];
			a.Sx += (t.X0 + t.X1 + 1) * 0.5; a.Sy += (t.Y0 + t.Y1 + 1) * 0.5;
			a.N++; a.Band = t.Id / 128; a.Feet = std::max(a.Feet, t.Y1 + 1);
			a.X0 = std::min(a.X0, t.X0); a.Y0 = std::min(a.Y0, t.Y0); a.X1 = std::max(a.X1, t.X1); a.Y1 = std::max(a.Y1, t.Y1);
			if(slSelfOn) slRep[t.Id] = key / 1024;
			if(m7DebugOn) slDbgBoxes.push_back({ t.X0 + (int)dstX, t.Y0 + (int)dstY, t.X1 + (int)dstX, t.Y1 + (int)dstY, key });
		}
		for(auto& kv : acc) {
			const SnesHdSpriteLightInfo& R = *sprLightRules[kv.first % 1024];
			const SlAcc& a = kv.second;
			const double cx = a.Sx / a.N, cy = a.Sy / a.N;
			const double feet = a.Feet;
			const int band = a.Band; // vue qui contient le sprite
			if(R.Glow > 0 || R.Halo > 0) {
				// lueur propre : independante de la position 3D (marche aussi pour Lakitu en l'air)
				float flick = 1.0f;
				if(R.Flicker > 0) {
					const float seed = (float)(kv.first / 1024) * 1.37f + (float)(kv.first % 1024) * 0.71f;
					float n = 0.6f * std::sin(tSec * R.FlickerSpeed + seed) + 0.4f * std::sin(tSec * R.FlickerSpeed * 2.31f + seed * 1.7f);
					flick = 1.0f - R.Flicker * (0.5f + 0.5f * n);
				}
				const int sc = (int)scale;
				slGlows.push_back({ kv.first / 1024, (a.X0 + (int)dstX) * sc, (a.Y0 + (int)dstY) * sc, (a.X1 + 1 + (int)dstX) * sc - 1, (a.Y1 + 1 + (int)dstY) * sc - 1,
					(float)((R.Color >> 16) & 0xFF) * flick, (float)((R.Color >> 8) & 0xFF) * flick, (float)(R.Color & 0xFF) * flick, R.Glow, R.Halo * (float)sc });
			}
			for(size_t v = 0; v < m7Views.size(); v++) {
				if((int)v != band) continue; // la lumiere nait dans la vue du sprite (elle se voit ensuite partout)
				const SnesHdM7Zone& zn = m7Zones[m7Views[v]];
				if(!zn.Perspective && !R.PlaneViews) continue; // plane=0 : pas sur la carte vue de dessus
				double u, w; float h;
				if(feet > zn.Y0 + 1 && feet <= zn.Y1 + 1) {
					// pose au sol : point de la carte sous ses pieds, hauteur = centre des tiles au-dessus du sol
					if(feet <= zn.Y0 + 1 || feet > zn.Y1 + 1) continue;
					if(!zn.Unproject(cx, std::clamp(feet - 0.5, (double)zn.Y0, (double)zn.Y1), u, w)) continue;
					double gsx, gsy, gppt;
					if(!zn.Project(u, w, 0.0, gsx, gsy, gppt) || gppt <= 0) continue;
					// auto : centre des tiles au-dessus du sol, limite a la moitie du rayon (les sprites lointains
					// de SMK sont plus grands que la perspective du sol : sans limite, la lumiere passerait au-dessus)
					h = R.Height >= 0 ? R.Height : (float)std::min(0.5 * R.Radius, std::max(0.0, (feet - cy) / gppt));
				} else {
					// hors du sol (Lakitu, objet en l'air) : point "en l'air" a distance=N devant la camera,
					// dans la direction du centre du sprite (meme stenope que la vue)
					if(R.AirDistance <= 0 || !zn.HasPinhole) continue;
					if(cy < zn.AreaY0 || cy > zn.AreaY1 + 1) continue;
					const double D = R.AirDistance, ppt = zn.Focal / D;
					const double L = (cx - zn.AxisX) / ppt;
					u = zn.Cx + zn.Fx * D + zn.Rx * L; w = zn.Cy + zn.Fy * D + zn.Ry * L;
					h = R.Height >= 0 ? R.Height : (float)std::max(0.0, zn.Height - (cy - zn.Horizon) / ppt);
				}
				const double r = R.Radius;
				const int sc = (int)scale;
				const int zoneTopHD = (zn.Y0 + (int)dstY) * sc, areaBotHD = (zn.AreaY1 + 1 + (int)dstY) * sc - 1;
				const double px[5] = { u, u - zn.Fx * r, u + zn.Fx * r, u - zn.Rx * r, u + zn.Rx * r };
				const double py[5] = { w, w - zn.Fy * r, w + zn.Fy * r, w - zn.Ry * r, w + zn.Ry * r };
				bool okP[5]; int nOk = 0;
				float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, pptMax = 0;
				for(int k = 0; k < 5; k++) {
					double sx, sy, ppt;
					okP[k] = zn.Project(px[k], py[k], 0.0, sx, sy, ppt) && zn.DepthOf(px[k], py[k]) > 1.0;
					if(!okP[k]) continue;
					nOk++;
					float hx = (float)((sx + dstX) * scale), hy = (float)((sy + dstY) * scale);
					x0 = std::min(x0, hx); x1 = std::max(x1, hx); y0 = std::min(y0, hy); y1 = std::max(y1, hy);
					pptMax = std::max(pptMax, (float)ppt);
				}
				if(nOk == 0) continue;
				if(!okP[1]) { x0 = 0; x1 = (float)outWidth - 1; y1 = (float)areaBotHD; }
				if(!okP[2]) y0 = (float)zoneTopHD;
				const float m = (float)(r * pptMax * scale);
				LightDraw d;
				d.X0 = std::max(0, (int)std::floor(x0 - m)); d.X1 = std::min((int)outWidth - 1, (int)std::ceil(x1 + m));
				d.Y0 = std::max(zoneTopHD, (int)std::floor(y0 - 2)); d.Y1 = std::min(areaBotHD, (int)std::ceil(y1 + 2));
				if(d.X0 > d.X1 || d.Y0 > d.Y1) continue;
				float flick = 1.0f;
				if(R.Flicker > 0) {
					const float seed = (float)(kv.first / 1024) * 1.37f + (float)(kv.first % 1024) * 0.71f;
					float n = 0.6f * std::sin(tSec * R.FlickerSpeed + seed) + 0.4f * std::sin(tSec * R.FlickerSpeed * 2.31f + seed * 1.7f);
					flick = 1.0f - R.Flicker * (0.5f + 0.5f * n);
				}
				const float k = R.Intensity * flick / 255.0f;
				d.U = (float)u; d.V = (float)w; d.H = h;
				d.R2 = (float)(r * r); d.InvR2 = 1.0f / d.R2;
				d.Cr = ((R.Color >> 16) & 0xFF) * k; d.Cg = ((R.Color >> 8) & 0xFF) * k; d.Cb = (R.Color & 0xFF) * k;
				if(R.Shadow) { d.Cr = -(255 - ((R.Color >> 16) & 0xFF)) * k; d.Cg = -(255 - ((R.Color >> 8) & 0xFF)) * k; d.Cb = -(255 - (R.Color & 0xFF)) * k; }
				d.Add = R.Additive;
				d.Group = kv.first / 1024; d.Self = R.SelfLight;
				viewLights[v].Lights.push_back(d);
				slLitKeys.insert(kv.first);
				if(m7DebugOn) slDbgLights.push_back({ (int)v, (float)u, (float)w, h, R.Color });
			}
		}
	}

	// <m7world> : soleil et lumieres de cette image, pour la passe GPU de l'image suivante
	for(size_t v = 0; v < 2; v++) {
		SnesHdM7LitCache& cc = s_m7Lit[v];
		cc.Ok = v < viewLights.size();
		cc.Lights.clear();
		if(!cc.Ok) continue;
		const ViewLighting& VL = viewLights[v];
		cc.Sun[0] = VL.Sx; cc.Sun[1] = VL.Sy; cc.Sun[2] = VL.Sz; cc.SunI = VL.SunI;
		cc.SunRGB[0] = VL.SunR / 255.0f; cc.SunRGB[1] = VL.SunG / 255.0f; cc.SunRGB[2] = VL.SunB / 255.0f;
		for(const LightDraw& d : VL.Lights) {
			SnesHdGpuLight l; l.U = d.U; l.V = d.V; l.H = d.H; l.R2 = d.R2; l.Cr = d.Cr; l.Cg = d.Cg; l.Cb = d.Cb; l.Add = d.Add;
			cc.Lights.push_back(l);
		}
	}

	// ====================================================================
	// <m7relief> : RENDU "VOXEL SPACE" d'une vue sur une bande de lignes HD (appele par composeBand)
	// Par colonne HD : on remonte le sol du bas de la vue vers l'horizon ; chaque point en relief
	// est projete (hauteur x pixels-par-texel) et remplit la colonne jusqu'au "plafond" deja dessine.
	// Ligne du dessus = couleur du dessus, en dessous = flanc (assombri). Les sprites plus proches
	// (ligne des pieds) restent devant ; le relief dessine devient a son tour un occulteur.
	// ====================================================================
	const uint8_t kReliefZ = 90;
	auto renderReliefBand = [&](size_t viewIndex, uint32_t bandY0, uint32_t bandY1) {
		const SnesHdM7Zone& zn = m7Zones[m7Views[viewIndex]];
		const int sc = (int)scale;
		const int zoneTopHD = (zn.Y0 + (int)dstY) * sc;
		const int zoneBotHD = (zn.Y1 + 1 + (int)dstY) * sc; // exclu
		const int areaTopHD = (zn.AreaY0 + (int)dstY) * sc;
		const int reach = (int)std::ceil(reliefMaxH * zn.Inv[zn.Count() - 1] * sc) + 2;
		const int rStart = std::min(zoneBotHD - 1, (int)bandY1 - 1 + reach);
		const int rEnd = std::max(zoneTopHD, (int)bandY0);
		if(rStart < rEnd) return;
		const int bandLo = std::max((int)bandY0, areaTopHD), bandHi = std::min((int)bandY1, zoneBotHD) - 1;
		if(bandLo > bandHi) return;

		// nombre de points par ligne HD (pas de la carte d'un bord a l'autre de la ligne, au centre de l'ecran), calcule une fois par ligne
		std::vector<int> kRow((size_t)(rStart - rEnd + 1), 1);
		{
			const double sxc = ((double)outWidth * 0.5) / sc - (double)dstX;
			for(int r = rEnd; r <= rStart; r++) {
				double ua, va, ub, vb;
				if(zn.Unproject(sxc, ((double)r + 0.02) / sc - (double)dstY, ua, va) && zn.Unproject(sxc, ((double)r + 0.98) / sc - (double)dstY, ub, vb)) {
					const double dd = std::sqrt((ua - ub) * (ua - ub) + (va - vb) * (va - vb));
					kRow[(size_t)(r - rEnd)] = std::clamp((int)std::ceil(dd / 2.0), 1, 16);
				}
			}
		}
		const std::vector<int>* cLo = viewIndex < relColLo.size() ? &relColLo[viewIndex] : nullptr;
		const std::vector<int>* cHi = viewIndex < relColHi.size() ? &relColHi[viewIndex] : nullptr;
		for(int hx = 0; hx < (int)outWidth; hx++) {
			const double sx = ((double)hx + 0.5) / sc - (double)dstX;
			// lignes du sol couvertes par une case a relief dans cette colonne (les lignes sans relief ne font que baisser le plafond)
			int rBot = rStart, rTop = rEnd;
			if(cLo && cHi) {
				const int lo = (*cLo)[(size_t)hx], hi = (*cHi)[(size_t)hx];
				if(hi < lo) continue;
				rBot = std::min(rStart, hi); rTop = std::max(rEnd, lo);
				if(rBot < rTop) continue;
			}
			int ceiling = rBot + 1;
			for(int r = rBot; r >= rTop; r--) {
				// Au loin, une ligne HD couvre plusieurs texels de la carte : un seul point par ligne sautait les petits reliefs
				// (pieces), qui apparaissaient / disparaissaient en avancant. Plusieurs points dans la ligne (assez pour un pas de
				// ~2 texels), du plus proche au plus loin : le premier relief touche est garde.
				const double syC = ((double)r + 0.5) / sc - (double)dstY;
				const int kSub = kRow[(size_t)(r - rEnd)];
				double sy = syC, u = 0, v = 0, fu = 0, fv = 0, tu = 0, tv = 0;
				int mu = 0, mv = 0, rx = 0, ry = 0;
				size_t cell = 0;
				SnesHdM7ReliefInfo* rl = nullptr;
				uint8_t hv = 0;
				bool anyOk = false;
				for(int j = kSub - 1; j >= 0 && hv == 0; j--) {
					const double syJ = kSub == 1 ? syC : ((double)r + ((double)j + 0.5) / (double)kSub) / sc - (double)dstY;
					double uj, vj;
					if(!zn.Unproject(sx, syJ, uj, vj)) continue;
					const double fuj = std::floor(uj), fvj = std::floor(vj);
					if(zn.LargeMap && (fuj < 0 || fvj < 0 || fuj > 1023 || fvj > 1023)) continue; // hors carte (tile 0)
					anyOk = true;
					const int muj = ((int)fuj) & 1023, mvj = ((int)fvj) & 1023;
					const size_t cj = (size_t)(mvj >> 3) * 128 + (size_t)(muj >> 3);
					SnesHdM7ReliefInfo* rj = cellRelief[cj];
					if(!rj) continue;
					const double tuj = ((double)(muj & 7) + (uj - fuj)) / 8.0, tvj = ((double)(mvj & 7) + (vj - fvj)) / 8.0;
					const int rsj = rj->Size;
					const int rxj = std::clamp((int)(tuj * rsj), 0, rsj - 1), ryj = std::clamp((int)(tvj * rsj), 0, rsj - 1);
					const uint8_t hj = rj->H[(size_t)ryj * rsj + rxj];
					if(hj == 0) continue;
					sy = syJ; u = uj; v = vj; fu = fuj; fv = fvj; mu = muj; mv = mvj; cell = cj; rl = rj; tu = tuj; tv = tvj; rx = rxj; ry = ryj; hv = hj;
				}
				(void)anyOk; (void)u; (void)v; (void)fu; (void)fv; (void)mu; (void)mv;
				if(!rl || hv == 0) { ceiling = std::min(ceiling, r); continue; }
				const int rs = rl->Size;
				const double hgt = rl->Height * (hv / 255.0);
				const int yt = std::max(areaTopHD, (int)std::floor((double)r + 0.5 - hgt * zn.InvAt(sy) * sc));
				if(yt >= ceiling) continue;

				// couleur du dessus : tile HD affichee dans cette case (animations comprises) ou PNG de relief
				uint32_t topC;
				SnesHdMode7Image* timg = m7CellTile.empty() ? nullptr : m7CellTile[cell];
				if(!rl->ColorFromPng && timg && !timg->TileMips.empty()) {
					const int dim = 8 * (int)timg->Scale;
					const int tx = std::clamp((int)(tu * dim), 0, dim - 1), ty = std::clamp((int)(tv * dim), 0, dim - 1);
					topC = timg->TileMips[0][(size_t)ty * dim + tx];
				} else {
					topC = rl->C[(size_t)ry * rs + rx];
				}
				const float side = rl->Sides;
				const uint32_t sideC = 0xFF000000 |
					((uint32_t)std::min(255.0f, ((topC >> 16) & 0xFF) * side) << 16) |
					((uint32_t)std::min(255.0f, ((topC >> 8) & 0xFF) * side) << 8) |
					(uint32_t)std::min(255.0f, (topC & 0xFF) * side);
				const float groundRow = (float)sy;
				const int y0 = std::max(yt, bandLo), y1 = std::min(ceiling - 1, bandHi);
				for(int yy = y0; yy <= y1; yy++) {
					const uint32_t idx = (uint32_t)yy * outWidth + (uint32_t)hx;
					if(kReliefZ < _zBuffer[idx]) continue;
					if(p3Occlusion) {
						const float sr2 = s_sprRow[idx];
						if(sr2 >= 0.0f && groundRow < sr2) continue; // sprite plus proche
						s_sprRow[idx] = groundRow;                    // le relief cache ce qui est plus loin
					}
					out[idx] = (yy == yt) ? (topC | 0xFF000000) : sideC;
					_zBuffer[idx] = kReliefZ;
				}
				ceiling = yt;
			}
		}
	};

	// ====================================================================
	// <m7billboard> : rendu des panneaux d'une vue sur une bande de lignes HD (appele par composeBand)
	// Du plus loin au plus proche ; un sprite ou un relief plus proche (ligne des pieds) reste devant ;
	// les pixels opaques du panneau deviennent a leur tour des occulteurs (particules, panneaux lointains).
	// ====================================================================
	auto renderBillboardBand = [&](size_t viewIndex, uint32_t bandY0, uint32_t bandY1) {
		const SnesHdM7Zone& zn = m7Zones[m7Views[viewIndex]];
		const int sc = (int)scale;
		const int clipY0 = std::max((int)bandY0, (zn.AreaY0 + (int)dstY) * sc);
		const int clipY1 = std::min((int)bandY1, (zn.AreaY1 + 1 + (int)dstY) * sc) - 1;
		if(clipY0 > clipY1) return;
		for(const BBDraw& d : bbDraws[viewIndex]) {
			const SnesHdM7BillboardInfo& bb = *d.B;
			const std::vector<uint32_t>& img = bb.Mips[d.Level];
			const int mw = (int)bb.MipW[d.Level], mh = (int)bb.MipH[d.Level];
			const float left = d.Cx - d.W * 0.5f, top = d.Bottom - d.H;
			const int x0 = std::max(0, (int)std::floor(left)), x1 = std::min((int)outWidth - 1, (int)std::ceil(left + d.W));
			const int y0 = std::max(clipY0, (int)std::floor(top)), y1 = std::min(clipY1, (int)std::ceil(d.Bottom) - 1);
			if(x0 > x1 || y0 > y1) continue;
			for(int yy = y0; yy <= y1; yy++) {
				const float tv = ((float)yy + 0.5f - top) / d.H * mh - 0.5f;
				if(tv < -0.5f || tv > mh - 0.5f) continue;
				const int iv = (int)std::floor(tv);
				const float fv = tv - iv;
				for(int xx = x0; xx <= x1; xx++) {
					const float tu = ((float)xx + 0.5f - left) / d.W * mw - 0.5f;
					if(tu < -0.5f || tu > mw - 0.5f) continue;
					const int iu = (int)std::floor(tu);
					const float fu = tu - iu;
					float acc[4] = { 0, 0, 0, 0 };
					const int qx[4] = { iu, iu + 1, iu, iu + 1 }, qy[4] = { iv, iv, iv + 1, iv + 1 };
					const float wq[4] = { (1 - fu) * (1 - fv), fu * (1 - fv), (1 - fu) * fv, fu * fv };
					for(int q = 0; q < 4; q++) {
						int cxq = std::clamp(qx[q], 0, mw - 1), cyq = std::clamp(qy[q], 0, mh - 1);
						uint32_t c = img[(size_t)cyq * mw + cxq];
						float ca = (float)(c >> 24) * wq[q];
						acc[0] += ca; acc[1] += ((c >> 16) & 0xFF) * ca; acc[2] += ((c >> 8) & 0xFF) * ca; acc[3] += (c & 0xFF) * ca;
					}
					if(acc[0] <= 0.5f) continue;
					const float aa = (acc[0] / 255.0f) * d.A;
					if(aa < 0.004f) continue;
					const uint32_t idx = (uint32_t)yy * outWidth + (uint32_t)xx;
					if(kReliefZ < _zBuffer[idx]) continue;
					if(p3Occlusion) {
						const float sr2 = s_sprRow[idx];
						if(sr2 >= 0.0f && d.GroundRow < sr2) continue; // sprite / relief plus proche
						if(aa >= 0.5f) s_sprRow[idx] = d.GroundRow;
					}
					const float sr = acc[1] / acc[0], sg = acc[2] / acc[0], sb = acc[3] / acc[0];
					const uint32_t dstC = out[idx];
					const float dr = (float)((dstC >> 16) & 0xFF), dg = (float)((dstC >> 8) & 0xFF), db = (float)(dstC & 0xFF);
					const float nr = dr + (sr - dr) * aa, ng = dg + (sg - dg) * aa, nb = db + (sb - db) * aa;
					out[idx] = 0xFF000000 | ((uint32_t)(nr + 0.5f) << 16) | ((uint32_t)(ng + 0.5f) << 8) | (uint32_t)(nb + 0.5f);
					if(aa >= 0.5f) _zBuffer[idx] = kReliefZ;
				}
			}
		}
	};

	// ====================================================================
	// <m7model> : rasterisation des triangles d'une vue sur une bande de lignes HD (appele par composeBand)
	// Tampon de profondeur entre modeles (1/profondeur), texture corrigee en perspective, eclairage par
	// sommet, test alpha ; ordre avec sprites / relief / panneaux par la "ligne du sol" (s_sprRow).
	// ====================================================================
	auto renderModelBand = [&](size_t viewIndex, uint32_t bandY0, uint32_t bandY1) {
		const SnesHdM7Zone& zn = m7Zones[m7Views[viewIndex]];
		const int sc = (int)scale;
		const int clipY0 = std::max((int)bandY0, (zn.AreaY0 + (int)dstY) * sc);
		const int clipY1 = std::min((int)bandY1, (zn.AreaY1 + 1 + (int)dstY) * sc) - 1;
		if(clipY0 > clipY1) return;
		for(const MTriDraw& d : mdDraws[viewIndex]) {
			const MVert& a = d.P[0]; const MVert& b = d.P[1]; const MVert& c = d.P[2];
			const float area = (b.X - a.X) * (c.Y - a.Y) - (c.X - a.X) * (b.Y - a.Y);
			if(std::abs(area) < 1e-4f) continue;
			const float invArea = 1.0f / area;
			const int x0 = std::max(0, (int)std::floor(std::min({ a.X, b.X, c.X })));
			const int x1 = std::min((int)outWidth - 1, (int)std::ceil(std::max({ a.X, b.X, c.X })));
			const int y0 = std::max(clipY0, (int)std::floor(std::min({ a.Y, b.Y, c.Y })));
			const int y1 = std::min(clipY1, (int)std::ceil(std::max({ a.Y, b.Y, c.Y })));
			if(x0 > x1 || y0 > y1) continue;
			const SnesHdPackBitmapInfo* tex = (d.M->Texture && !d.M->Texture->PixelData.empty() && d.M->Texture->Width > 0) ? d.M->Texture : nullptr;
			const int tw = tex ? (int)tex->Width : 0, th = tex ? (int)tex->Height : 0;
			const float kr = (float)((d.M->Kd >> 16) & 0xFF) / 255.0f, kg = (float)((d.M->Kd >> 8) & 0xFF) / 255.0f, kb = (float)(d.M->Kd & 0xFF) / 255.0f;
			for(int yy = y0; yy <= y1; yy++) {
				const float py = (float)yy + 0.5f;
				for(int xx = x0; xx <= x1; xx++) {
					const float px = (float)xx + 0.5f;
					float w0 = ((b.X - px) * (c.Y - py) - (c.X - px) * (b.Y - py)) * invArea;
					float w1 = ((c.X - px) * (a.Y - py) - (a.X - px) * (c.Y - py)) * invArea;
					float w2 = 1.0f - w0 - w1;
					if(w0 < 0 || w1 < 0 || w2 < 0) continue;
					const float W = w0 * a.W + w1 * b.W + w2 * c.W;
					if(W <= 0) continue;
					const uint32_t idx = (uint32_t)yy * outWidth + (uint32_t)xx;
					if(W <= s_modelW[idx]) continue;              // un autre modele est plus proche
					if(kReliefZ < _zBuffer[idx]) continue;
					const float iW = 1.0f / W;
					const float gr = (w0 * a.GR * a.W + w1 * b.GR * b.W + w2 * c.GR * c.W) * iW;
					if(p3Occlusion) { const float sr2 = s_sprRow[idx]; if(sr2 >= 0.0f && gr < sr2) continue; }
					float r = kr * 255.0f, g = kg * 255.0f, bl = kb * 255.0f, al = 1.0f;
					if(tex) {
						float tu = (w0 * a.U * a.W + w1 * b.U * b.W + w2 * c.U * c.W) * iW;
						float tv = (w0 * a.V * a.W + w1 * b.V * b.W + w2 * c.V * c.W) * iW;
						tu = tu - std::floor(tu); tv = tv - std::floor(tv);
						float fx = tu * tw - 0.5f, fy = (1.0f - tv) * th - 0.5f; // OBJ : v vers le haut
						int ix = (int)std::floor(fx), iy = (int)std::floor(fy);
						float ax = fx - ix, ay = fy - iy;
						float acc[4] = { 0, 0, 0, 0 };
						const int qx[4] = { ix, ix + 1, ix, ix + 1 }, qy[4] = { iy, iy, iy + 1, iy + 1 };
						const float wq[4] = { (1 - ax) * (1 - ay), ax * (1 - ay), (1 - ax) * ay, ax * ay };
						for(int q = 0; q < 4; q++) {
							int cx = ((qx[q] % tw) + tw) % tw, cy = ((qy[q] % th) + th) % th;
							uint32_t col = tex->PixelData[(size_t)cy * tw + cx];
							float ca = (float)(col >> 24) * wq[q];
							acc[0] += ca; acc[1] += ((col >> 16) & 0xFF) * ca; acc[2] += ((col >> 8) & 0xFF) * ca; acc[3] += (col & 0xFF) * ca;
						}
						if(acc[0] < 127.5f) continue; // decoupe (feuillages, grillages)
						al = 1.0f;
						r *= acc[1] / acc[0] / 255.0f; g *= acc[2] / acc[0] / 255.0f; bl *= acc[3] / acc[0] / 255.0f;
					}
					const float lit = w0 * a.L + w1 * b.L + w2 * c.L;
					r = std::min(255.0f, r * lit); g = std::min(255.0f, g * lit); bl = std::min(255.0f, bl * lit);
					const float aa = al * d.A;
					const uint32_t dstC = out[idx];
					const float dr = (float)((dstC >> 16) & 0xFF), dg = (float)((dstC >> 8) & 0xFF), db = (float)(dstC & 0xFF);
					const float nr = dr + (r - dr) * aa, ng = dg + (g - dg) * aa, nb = db + (bl - db) * aa;
					out[idx] = 0xFF000000 | ((uint32_t)(nr + 0.5f) << 16) | ((uint32_t)(ng + 0.5f) << 8) | (uint32_t)(nb + 0.5f);
					if(aa >= 0.5f) {
						s_modelW[idx] = W;
						_zBuffer[idx] = kReliefZ;
						if(p3Occlusion) s_sprRow[idx] = gr;
					}
				}
			}
		}
	};

	// ====================================================================
	// <m7model> GPU : fusion de l'image de la carte graphique sur une bande (appele par composeBand)
	// couleur premultipliee + ligne du sol par pixel ; memes regles de profondeur que le moteur processeur
	// ====================================================================
	auto renderGpuModelBand = [&](uint32_t bandY0, uint32_t bandY1) {
		// seulement le rectangle relu depuis la carte graphique
		const int y0 = std::max((int)bandY0, gpuRy0), y1 = std::min((int)std::min(bandY1, hdHeight) - 1, gpuRy1);
		const int rw = gpuMapW;
		for(int yy = y0; yy <= y1; yy++) {
			const size_t srcRow = (size_t)(gpuMapH - 1 - (yy - gpuRy0)) * rw; // tampon OpenGL : lignes de bas en haut
			const uint32_t* srcC = gpuMapC + srcRow;
			const float* srcG = gpuMapG + srcRow;
			for(int xx = gpuRx0; xx <= gpuRx1; xx++) {
				const uint32_t idx = (uint32_t)yy * outWidth + (uint32_t)xx;
				const uint32_t c = srcC[xx - gpuRx0];
				const uint32_t a8 = c >> 24;
				if(a8 == 0) continue;
				if(kReliefZ < _zBuffer[idx]) continue;
				float gr = srcG[xx - gpuRx0];
				bool worldPx = false; // <m7world> eclaire par la carte graphique : ligne du sol + 100000
				if(gr >= 50000.0f) { gr -= 100000.0f; worldPx = true; }
				if(p3Occlusion) {
					const float sr2 = s_sprRow[idx];
					// tolerance de 2 lignes : le sol du modele sous les pieds d'un sprite (calcule par une autre projection que le jeu)
					// ne doit pas manger le bas du sprite (roues des karts, chiffres du HUD poses sur la piste)
					if(sr2 >= 0.0f && (gr < 0.0f || gr < sr2 + 2.0f)) continue; // sprite / relief / panneau plus proche
				}
				if(a8 == 255) {
					out[idx] = c; // opaque (cas courant) : couleur premultipliee = couleur finale
				} else {
					// couleur premultipliee : out = fond x (1 - a) + couleur (entiers, /255 arrondi)
					const uint32_t ia = 255 - a8, d = out[idx];
					auto ch = [&](int sh) -> uint32_t {
						const uint32_t x = ((d >> sh) & 0xFF) * ia + 128;
						return std::min(255u, ((x + (x >> 8)) >> 8) + ((c >> sh) & 0xFF));
					};
					out[idx] = 0xFF000000 | (ch(16) << 16) | (ch(8) << 8) | ch(0);
				}
				if(a8 >= 128) {
					_zBuffer[idx] = kReliefZ;
					if(p3Occlusion && gr >= 0.0f) s_sprRow[idx] = gr;
					if(gpuWorldLit) s_m7WorldPx[idx] = worldPx ? 1 : 0;
				}
			}
		}
	};

	// ====================================================================
	// <m7Effect> : dessin des particules d'une vue sur une bande (appele par composeBand)
	// ====================================================================
	const uint8_t kFxZ = 95;
	auto renderFxBand = [&](size_t viewIndex, uint32_t bandY0, uint32_t bandY1) {
		const SnesHdM7Zone& zn = m7Zones[m7Views[viewIndex]];
		const int clipY0 = std::max((int)bandY0, (zn.AreaY0 + (int)dstY) * (int)scale);
		const int clipY1 = std::min((int)bandY1, (zn.AreaY1 + 1 + (int)dstY) * (int)scale) - 1;
		if(clipY0 > clipY1) return;
		for(const FxDraw& d : fxDraws[viewIndex]) {
			int x0 = std::max(0, (int)std::floor(d.Cx - d.HalfW)), x1 = std::min((int)outWidth - 1, (int)std::ceil(d.Cx + d.HalfW));
			int y0 = std::max(clipY0, (int)std::floor(d.Cy - d.HalfH)), y1 = std::min(clipY1, (int)std::ceil(d.Cy + d.HalfH));
			if(x0 > x1 || y0 > y1) continue;
			const SnesHdPackBitmapInfo* tex = d.Tex;
			const int texW = tex ? (int)tex->Width : 0, texH = tex ? (int)tex->Height : 0;
			for(int yy = y0; yy <= y1; yy++) {
				const float dy = (float)yy + 0.5f - d.Cy;
				for(int xx = x0; xx <= x1; xx++) {
					const float dx = (float)xx + 0.5f - d.Cx;
					float sa, sr, sg, sb;
					if(tex) {
						int iu = (int)((dx / d.HalfW * 0.5f + 0.5f) * texW), iv = (int)((dy / d.HalfH * 0.5f + 0.5f) * texH);
						if(iu < 0 || iv < 0 || iu >= texW || iv >= texH) continue;
						uint32_t c = tex->PixelData[(size_t)iv * texW + iu];
						sa = (float)(c >> 24) / 255.0f; if(sa <= 0.002f) continue;
						sr = (float)((c >> 16) & 0xFF); sg = (float)((c >> 8) & 0xFF); sb = (float)(c & 0xFF);
					} else {
						float dd = std::sqrt(dx * dx + dy * dy) / d.HalfW;
						if(dd >= 1.0f) continue;
						float s = 1.0f - dd * dd;
						sa = s * s; sr = sg = sb = 255.0f;
					}
					const float aa = sa * d.A;
					if(aa < 0.004f) continue;
					const uint32_t idx = (uint32_t)yy * outWidth + (uint32_t)xx;
					if(kFxZ < _zBuffer[idx]) continue;
					if(p3Occlusion) { const float sr2 = s_sprRow[idx]; if(sr2 >= 0.0f && d.GroundRow < sr2) continue; } // derriere un objet
					const uint32_t dstC = out[idx];
					const float dr = (float)((dstC >> 16) & 0xFF), dg = (float)((dstC >> 8) & 0xFF), db = (float)(dstC & 0xFF);
					const float cr = sr * d.R, cg = sg * d.G, cb = sb * d.B;
					float nr, ng, nb;
					if(d.Add) { nr = std::min(255.0f, dr + cr * aa); ng = std::min(255.0f, dg + cg * aa); nb = std::min(255.0f, db + cb * aa); }
					else { nr = dr + (cr - dr) * aa; ng = dg + (cg - dg) * aa; nb = db + (cb - db) * aa; }
					out[idx] = 0xFF000000 | ((uint32_t)(nr + 0.5f) << 16) | ((uint32_t)(ng + 0.5f) << 8) | (uint32_t)(nb + 0.5f);
				}
			}
		}
	};

	auto render3DBand = [&](size_t drawIndex, uint32_t bandY0, uint32_t bandY1) {
		const SnesHdParticles3DInfo& pi = *hdParts3D[drawIndex / 2];
		const int v = (int)(drawIndex % 2);
		const SnesHdM7Zone& zn = m7Zones[m7Views[v]];
		const std::vector<P3Draw>& dl = p3Draws[drawIndex];
		const int clipY0 = std::max((int)bandY0, (zn.AreaY0 + (int)dstY) * (int)scale);
		const int clipY1 = std::min((int)bandY1, (zn.AreaY1 + 1 + (int)dstY) * (int)scale) - 1;
		if(clipY0 > clipY1) return;
		const SnesHdPackBitmapInfo* tex = (pi.Texture && !pi.Texture->PixelData.empty() && pi.Texture->Width > 0) ? pi.Texture : nullptr;
		const int texW = tex ? (int)tex->Width : 0, texH = tex ? (int)tex->Height : 0;
		const uint8_t z = (uint8_t)std::clamp(pi.ZIndex, 0, 255);
		for(const P3Draw& d : dl) {
			const bool strk = d.HalfL > 0.0f; // stretch= : rectangle oriente selon le mouvement
			const float hw = d.HalfW, hh = strk ? d.HalfL : d.HalfH;
			const float ex = strk ? std::fabs(d.Ux) * hh + std::fabs(d.Uy) * hw : d.HalfW;
			const float ey = strk ? std::fabs(d.Uy) * hh + std::fabs(d.Ux) * hw : d.HalfH;
			int x0 = std::max(0, (int)std::floor(d.Cx - ex)), x1 = std::min((int)outWidth - 1, (int)std::ceil(d.Cx + ex));
			int y0 = std::max(clipY0, (int)std::floor(d.Cy - ey)), y1 = std::min(clipY1, (int)std::ceil(d.Cy + ey));
			if(x0 > x1 || y0 > y1) continue;
			for(int yy = y0; yy <= y1; yy++) {
				const float dy0 = (float)yy + 0.5f - d.Cy;
				for(int xx = x0; xx <= x1; xx++) {
					const float dx0 = (float)xx + 0.5f - d.Cx;
					float dx = dx0, dy = dy0; // repere local : x en travers, y le long du mouvement (queue -> tete)
					if(strk) { dx = dx0 * d.Uy - dy0 * d.Ux; dy = dx0 * d.Ux + dy0 * d.Uy; }
					float sa, sr, sg, sb;
					if(tex) {
						float u = (dx / hw * 0.5f + 0.5f) * texW - 0.5f;
						float vv = (dy / hh * 0.5f + 0.5f) * texH - 0.5f;
						if(u < -0.5f || vv < -0.5f || u > texW - 0.5f || vv > texH - 0.5f) continue;
						int iu = (int)std::floor(u), iv = (int)std::floor(vv);
						float fu = u - iu, fv = vv - iv;
						float acc[4] = { 0, 0, 0, 0 };
						const int qx[4] = { iu, iu + 1, iu, iu + 1 }, qy[4] = { iv, iv, iv + 1, iv + 1 };
						const float wq[4] = { (1 - fu) * (1 - fv), fu * (1 - fv), (1 - fu) * fv, fu * fv };
						for(int q = 0; q < 4; q++) {
							int cxq = std::clamp(qx[q], 0, texW - 1), cyq = std::clamp(qy[q], 0, texH - 1);
							uint32_t c = tex->PixelData[(size_t)cyq * texW + cxq];
							float ca = (float)(c >> 24) * wq[q];
							acc[0] += ca; acc[1] += ((c >> 16) & 0xFF) * ca; acc[2] += ((c >> 8) & 0xFF) * ca; acc[3] += (c & 0xFF) * ca;
						}
						if(acc[0] <= 0.5f) continue;
						sa = acc[0] / 255.0f; sr = acc[1] / acc[0]; sg = acc[2] / acc[0]; sb = acc[3] / acc[0];
					} else {
						const float ey2 = strk ? std::max(0.0f, std::fabs(dy) - (hh - hw)) : dy; // capsule si trainee
						float dd = std::sqrt(dx * dx + ey2 * ey2) / hw;
						if(dd >= 1.0f) continue;
						float s = 1.0f - dd * dd;
						sa = s * s; sr = sg = sb = 255.0f;
					}
					const float aa = sa * d.A;
					if(aa < 0.004f) continue;
					const uint32_t idx = (uint32_t)yy * outWidth + (uint32_t)xx;
					if(z < _zBuffer[idx]) continue;
					if(p3Occlusion) { const float sr2 = s_sprRow[idx]; if(sr2 >= 0.0f && d.GroundRow < sr2) continue; } // derriere un sprite
					const uint32_t dstC = out[idx];
					const float dr = (float)((dstC >> 16) & 0xFF), dg = (float)((dstC >> 8) & 0xFF), db = (float)(dstC & 0xFF);
					const float cr = sr * d.R, cg = sg * d.G, cb = sb * d.B;
					float nr, ng, nb;
					if(pi.Additive) {
						nr = std::min(255.0f, dr + cr * aa); ng = std::min(255.0f, dg + cg * aa); nb = std::min(255.0f, db + cb * aa);
					} else {
						nr = dr + (cr - dr) * aa; ng = dg + (cg - dg) * aa; nb = db + (cb - db) * aa;
					}
					out[idx] = 0xFF000000 | ((uint32_t)(nr + 0.5f) << 16) | ((uint32_t)(ng + 0.5f) << 8) | (uint32_t)(nb + 0.5f);
				}
			}
		}
	};

	// <m7model> GPU : recuperation de l'image dessinee pendant la phase Mode 7 / sprites
	// tampons PBO lus sur place (plus de copie de ~16 Mo par image) ; UnmapModels apres la composition
	if(gpuModelsOn) {
		SnesHdPassTimer tmGpuF(_gpuFetchMs);
		gpuModelsOn = SnesHdGpu::Get().MapModels(gpuMapC, gpuMapG, gpuMapW, gpuMapH);
		if(gpuModelsOn && (gpuMapW != gpuRx1 - gpuRx0 + 1 || gpuMapH != gpuRy1 - gpuRy0 + 1)) { SnesHdGpu::Get().UnmapModels(); gpuModelsOn = false; }
	}

	_prepEffectsMs += msSince(tPrep3);
	const auto tPrep4 = std::chrono::steady_clock::now();
	std::vector<RenderTask> tasks;

	for(size_t i = 0; i < hdOverlays.size(); i++) {
		if(ovActive[i]) tasks.push_back({ hdOverlays[i]->ZIndex, 2, 0, i });
	}
	for(size_t i = 0; i < _framePack->Liquids.size(); i++) {
		if(_framePack->Liquids[i]->Active) tasks.push_back({ _framePack->Liquids[i]->ZIndex, 9, 0, i });
	}
	for(size_t i = 0; i < _framePack->Perspectives.size(); i++) {
		SnesHdPerspectiveInfo& pp = *_framePack->Perspectives[i];
		pp.Active = pp.MatchesCondition();
		if(pp.Active) tasks.push_back({ pp.ZIndex, 10, 0, i });
		static uint32_t ppDiagFrame = 0;
		if(pp.Active && (ppDiagFrame++ % 300) == 0) {
			MessageManager::Log("[2DPerspective] actif : z " + std::to_string(pp.ZIndex) + ", horizon " + std::to_string((int)pp.Horizon) + ", limit +" + std::to_string((int)pp.LimitOffset) + ", texture " + (pp.Texture ? std::to_string(pp.Texture->Width) + "x" + std::to_string(pp.Texture->Height) : std::string("absente")) + ", pixels dessines (300 images) : " + std::to_string(SnesHdPerspectiveDrawn.exchange(0)) + ".");
		}
	}
	for(size_t i = 0; i < p3Draws.size(); i++) {
		if(!p3Draws[i].empty()) tasks.push_back({ hdParts3D[i / 2]->ZIndex, 3, 0, i });
	}
	if(reliefOn) {
		for(size_t v = 0; v < m7Views.size(); v++) tasks.push_back({ (int)kReliefZ, 4, 0, v });
	}
	for(size_t v = 0; v < bbDraws.size(); v++) {
		if(!bbDraws[v].empty()) tasks.push_back({ (int)kReliefZ, 5, 0, v }); // apres le relief (meme Z, type 5)
	}
	for(size_t v = 0; v < mdDraws.size(); v++) {
		if(!mdDraws[v].empty()) tasks.push_back({ (int)kReliefZ, 6, 0, v }); // modeles 3D (meme Z, type 6)
	}
	if(gpuModelsOn) tasks.push_back({ (int)kReliefZ, 7, 0, 0 }); // modeles 3D dessines par la carte graphique
	for(size_t v = 0; v < fxDraws.size(); v++) {
		if(!fxDraws[v].empty()) tasks.push_back({ (int)kFxZ, 8, 0, v }); // <m7Effect> (flammes, fumee)
	}

	for(size_t i = 0; i < _framePack->Backgrounds.size(); i++) {
		auto& bg = _framePack->Backgrounds[i];
		if(!bg->MatchesCondition()) continue;
		tasks.push_back({ bg->ZIndex, 0, 0, i });
	}

	for(size_t i = 0; i < tilesToExpand.size(); i++) {
		tasks.push_back({ (int)tilesToExpand[i].zIndex, 1, (int)tilesToExpand[i].oamIndex, i });
	}

	std::stable_sort(tasks.begin(), tasks.end(), [](const RenderTask& a, const RenderTask& b) {
		if(a.zIndex != b.zIndex) {
			return a.zIndex < b.zIndex;
		}
		if(a.type != b.type) {
			return a.type < b.type;
		}
		return a.oamIndex > b.oamIndex;
	});


	uint32_t hdWidth = outWidth;
	// Bande 16:9 en pixels HD (0 si desactivee) : les fonds commencent apres cette bande
	uint32_t wsBandPx = wsExt * scale;

	// Preparation SEQUENTIELLE des backgrounds (image d'animation courante + PNG charge),
	// avant de repartir la composition sur plusieurs coeurs.
	std::vector<char> bgReady(_framePack->Backgrounds.size(), 0);
	for(const auto& task : tasks) {
		if(task.type != 0) continue;
		auto& bg = _framePack->Backgrounds[task.index];
		if(bg->IsAnimated && !bg->AnimFrames.empty() && bg->FramesBetweenSteps > 0) {
			uint32_t currentFrame = _framePack->ScreenInfo.FrameNumber;
			int totalFrames = (int)bg->AnimFrames.size();
			int currentAnimIndex = (currentFrame / bg->FramesBetweenSteps) % totalFrames;
			bg->Bitmap = bg->AnimFrames[currentAnimIndex];
		}
		if(bg->Bitmap == nullptr) continue;
		bg->Bitmap->Init();
		if(bg->Bitmap->PixelData.empty() || bg->Bitmap->Width == 0 || bg->Bitmap->Height == 0) continue;
		bgReady[task.index] = 1;
	}

	// Composition d'une BANDE de lignes HD [bandY0, bandY1[ : toutes les taches dans l'ordre
	// (backgrounds + tiles/sprites tries par Z). Les bandes sont disjointes -> resultat identique
	// a un rendu sequentiel, mais reparti sur plusieurs coeurs.
	// Couverture <2DLiquid> mask=1 : un tampon par Z utile, remis a zero chaque image
	for(auto& liqPtr : _framePack->Liquids) {
		if(liqPtr->Active && liqPtr->MaskBg) bgCover[liqPtr->ZIndex].assign((size_t)outWidth * hdHeight, 0);
		if(liqPtr->Active && liqPtr->MaskBg && liqPtr->HasMaskKey) bgKey[liqPtr->ZIndex] = (int64_t)liqPtr->MaskKey;
	}

	// <2DReflect> : ordonnee HD du sol par pixel et masque des sprites, remis a zero chaque image
	const bool reflOn = !_framePack->Reflects.empty();
	const int reflZ = reflOn ? _framePack->Reflects[0].ZIndex : -1;
	static std::vector<float> s_reflFloor;
	static std::vector<uint8_t> s_reflSpr;
	if(reflOn) {
	    s_reflFloor.assign((size_t)outWidth * hdHeight, std::nanf(""));
	    s_reflSpr.assign((size_t)outWidth * hdHeight, 0);
	}

	// Diorama SNES (doc 59) : <background> du pack captures entierement (meme sous les sprites et le HUD) pour remplir les couches
	uint32_t* dioBgCol = nullptr;
	uint8_t* dioBgZ = nullptr;
	uint32_t* dioTrCol = nullptr; // diorama : dernier pixel de tile semi-transparent pose (bord anticrenele d'un sprite HD)
	uint8_t* dioTrZ = nullptr;
	uint8_t* dioTrG = nullptr;  // diorama : groupe <DioramaDepth> de la tile de ce bord
	uint8_t* dioOwnG = nullptr; // diorama : groupe de la derniere tile opaque posee (0 = aucun, ou un fond / pixel SD par-dessus)
	uint16_t* dioOwnSl = nullptr; // diorama : regles <DioramaSprites>tile= de la derniere tile opaque posee (indice + 1, 0 = aucune)
	uint16_t* dioTrSl = nullptr;  // diorama : idem pour le bord semi-transparent
	uint8_t dioPileMask = 0; // piles de fonds utilisees par cette image (bit m = BG d'ancrage m + 1)
	const auto tDioCap = std::chrono::steady_clock::now();
	if(_framePack->Dio && _framePack->DioRecord) {
		const size_t np = (size_t)outWidth * hdHeight;
		// une pile par BG d'ancrage (masterLayer 1..4) : le desert (BG2) n'est pas ecrase par le cadre d'interface (BG3) ;
		// seules les piles des fonds actifs de cette image sont videes (et lues par le diorama)
		for(const auto& task : tasks) {
			if(task.type == 0 && bgReady[task.index]) dioPileMask |= (uint8_t)(1u << std::clamp(_framePack->Backgrounds[task.index]->MasterScrollLayer - 1, 0, 3));
		}
		if(_dioBgCol.size() != np * 4) { _dioBgCol.assign(np * 4, 0u); _dioBgZ.assign(np * 4, 0); }
		else {
			for(int m = 0; m < 4; m++) {
				if(!(dioPileMask & (1u << m))) continue;
				memset(_dioBgCol.data() + (size_t)m * np, 0, np * sizeof(uint32_t)); memset(_dioBgZ.data() + (size_t)m * np, 0, np);
			}
		}
		dioBgCol = _dioBgCol.data(); dioBgZ = _dioBgZ.data();
		if(_dioTrCol.size() != np) { _dioTrCol.assign(np, 0u); _dioTrZ.assign(np, 0); }
		else { memset(_dioTrCol.data(), 0, np * sizeof(uint32_t)); memset(_dioTrZ.data(), 0, np); }
		dioTrCol = _dioTrCol.data(); dioTrZ = _dioTrZ.data();
		if(_dioTrG.size() != np) { _dioTrG.assign(np, 0); _dioOwnG.assign(np, 0); }
		else { memset(_dioTrG.data(), 0, np); memset(_dioOwnG.data(), 0, np); }
		dioTrG = _dioTrG.data(); dioOwnG = _dioOwnG.data();
		if(_dioOwnSl.size() != np) { _dioOwnSl.assign(np, 0); _dioTrSl.assign(np, 0); }
		else { memset(_dioOwnSl.data(), 0, np * sizeof(uint16_t)); memset(_dioTrSl.data(), 0, np * sizeof(uint16_t)); }
		dioOwnSl = _dioOwnSl.data(); dioTrSl = _dioTrSl.data();
		_dioCapMs += msSince(tDioCap);
	}

	auto composeBand = [&](uint32_t bandY0, uint32_t bandY1) {
	for(const auto& task : tasks) {
		SnesHdCmpTimer cmpT((task.type == 1 || task.type < 0 || task.type > 11) ? -1 : task.type);
		if(task.type == 9) {
			renderLiquidBand(task.index, bandY0, bandY1);
			continue;
		}
		if(task.type == 10) {
			renderPerspectiveBand(task.index, bandY0, bandY1);
			continue;
		}
		if(task.type == 2) {
			renderOverlayBand(task.index, bandY0, bandY1);
			continue;
		}
		if(task.type == 3) {
			render3DBand(task.index, bandY0, bandY1);
			continue;
		}
		if(task.type == 4) {
			renderReliefBand(task.index, bandY0, bandY1);
			continue;
		}
		if(task.type == 5) {
			renderBillboardBand(task.index, bandY0, bandY1);
			continue;
		}
		if(task.type == 6) {
			renderModelBand(task.index, bandY0, bandY1);
			continue;
		}
		if(task.type == 7) {
			renderGpuModelBand(bandY0, bandY1);
			continue;
		}
		if(task.type == 8) {
			renderFxBand(task.index, bandY0, bandY1);
			continue;
		}
		if(task.type == 0) {
			auto& bg = _framePack->Backgrounds[task.index];
			if(!bgReady[task.index]) continue;
			const bool bgIgn = ign2dOn && bg->IsIgnored2D(); // <Ignore2DOverlays> : fond entier

			int bgWidth = bg->Bitmap->Width;
			int bgHeight = bg->Bitmap->Height;
			int bgIndex = bg->MasterScrollLayer - 1;
			// ramx= / ramy= : defilement de base lu en RAM (remplace celui de la couche maitre)
			float ramVal = 0.0f;
			const bool useRamX = !bg->RamScrollX.Empty() && _framePack->EvalWatchExpr(bg->RamScrollX, ramVal);
			const int ramX = (int)ramVal;
			const bool useRamY = !bg->RamScrollY.Empty() && _framePack->EvalWatchExpr(bg->RamScrollY, ramVal);
			const int ramY = (int)ramVal;

			for(uint32_t hdY = bandY0; hdY < bandY1; hdY++) {
				uint32_t sdY = hdY / scale;
				int masterScrollX = 0, masterScrollY = 0;

				if(bgIndex >= 0 && bgIndex < 4 && sdY < 240) {
					auto& screenInfo = _framePack->ScreenInfo;
					masterScrollX = screenInfo.ScanlineHScroll[sdY][bgIndex];
					masterScrollY = screenInfo.ScanlineVScroll[sdY][bgIndex];
				}
				if(useRamX) masterScrollX = ramX;
				if(useRamY) masterScrollY = ramY;

				int calcScrollX = 0;
				int calcScrollY = 0;
				uint32_t currentFrame = _framePack->ScreenInfo.FrameNumber;

				switch(bg->ScrollSpeedOperator) {
					case SnesHdBackgroundInfo::ScrollOperator::Divide:
						calcScrollX = (bg->ScrollXRatio != 0.0f) ? (int)(masterScrollX / bg->ScrollXRatio) : masterScrollX;
						calcScrollY = (bg->ScrollYRatio != 0.0f) ? (int)(masterScrollY / bg->ScrollYRatio) : masterScrollY;
						break;
					case SnesHdBackgroundInfo::ScrollOperator::Plus:
						calcScrollX = masterScrollX + (int)(bg->ScrollXRatio * currentFrame);
						calcScrollY = masterScrollY + (int)(bg->ScrollYRatio * currentFrame);
						break;
					case SnesHdBackgroundInfo::ScrollOperator::Minus:
						calcScrollX = masterScrollX - (int)(bg->ScrollXRatio * currentFrame);
						calcScrollY = masterScrollY - (int)(bg->ScrollYRatio * currentFrame);
						break;
					case SnesHdBackgroundInfo::ScrollOperator::Multiply:
					default:
						calcScrollX = (int)(masterScrollX * bg->ScrollXRatio);
						calcScrollY = (int)(masterScrollY * bg->ScrollYRatio);
						break;
				}

				int lineScrollY = (calcScrollY * scale) + (bg->OffsetY * scale);
				int lineScrollX = (calcScrollX * scale) + (bg->OffsetX * scale);

				int pngY = bg->TileY ? ((hdY + lineScrollY) % bgHeight + bgHeight) % bgHeight : (hdY + lineScrollY);
				if(!bg->TileY && (pngY < 0 || pngY >= bgHeight)) continue;

				uint32_t pngBaseRowIndex = pngY * bgWidth;
				uint32_t outBaseRowIndex = hdY * hdWidth;
				// <2DReflect> : ordonnee HD du bord superieur du PNG du sol, pour chaque colonne de cette ligne
				if(reflOn && bg->ZIndex == reflZ && bg->Bitmap && !bg->Bitmap->TopEdgeHd.empty()) {
				    for(uint32_t hX = 0; hX < hdWidth; hX++) {
				        int pX = (int)hX - (int)wsBandPx + lineScrollX;
				        bool okX = true;
				        if(bg->TileX) { pX %= bgWidth; if(pX < 0) pX += bgWidth; }
				        else if(pX < 0 || pX >= bgWidth) okX = false;
				        if(!okX) continue;
				        const int32_t edge = bg->Bitmap->TopEdgeHd[(size_t)pX];
				        if(edge >= 0) s_reflFloor[outBaseRowIndex + hX] = (float)edge - (float)lineScrollY;
				    }
				}

				auto blendPixel = [&](int localPngX, uint32_t localHdX) {
					uint32_t pixelColor = bg->Bitmap->PixelData[pngBaseRowIndex + localPngX];
	// <2DTexture> : couleur du fond remplacee par la texture (zindex du fond, defilement de la couche)
	if(bg->ZIndex >= 0 && bg->ZIndex < 256 && !_framePack->Textures2D[bg->ZIndex].empty()) {
		pixelColor = SnesHdApplyTexture2D(_framePack->Textures2D[bg->ZIndex], pixelColor, (int)localHdX, (int)hdY, masterScrollX, masterScrollY, (int)scale);
	}
					uint32_t alpha = (pixelColor >> 24);

					if(bg->AlphaFactor < 1.0f) {
						alpha = static_cast<uint32_t>(alpha * bg->AlphaFactor);
					}

					if(alpha > 0) {
						uint32_t outIdx = outBaseRowIndex + localHdX;
						// <2DLiquid> mask=1 : on note la couverture de ce fond (lignes de cette bande seulement)
						if(bg->ZIndex >= 0 && bg->ZIndex < 256 && !bgCover[bg->ZIndex].empty()) {
							// maskcolor : une couleur cle compte comme transparente (pas de couverture)
							const bool keyed = bgKey[bg->ZIndex] >= 0 && (int64_t)(pixelColor & 0xFFFFFFu) == bgKey[bg->ZIndex];
							const uint32_t cov = keyed ? 0u : alpha;
							uint8_t& cv = bgCover[bg->ZIndex][outIdx];
							if(cov > cv) cv = (uint8_t)cov;
						}

						if(dioBgCol) { // diorama : fonds du pack empiles par Z, sans test de profondeur
							const size_t bgPile = (size_t)std::clamp(bg->MasterScrollLayer - 1, 0, 3) * ((size_t)outWidth * hdHeight);
							uint32_t& dc = dioBgCol[bgPile + outIdx];
							if(alpha == 255 || (dc >> 24) == 0) dc = (pixelColor & 0xFFFFFFu) | (alpha << 24);
							else {
								const uint32_t ia = 255 - alpha;
								const uint32_t rb = (((pixelColor & 0xFF00FFu) * alpha + (dc & 0xFF00FFu) * ia) >> 8) & 0xFF00FFu;
								const uint32_t g = (((pixelColor & 0x00FF00u) * alpha + (dc & 0x00FF00u) * ia) >> 8) & 0x00FF00u;
								dc = rb | g | (std::max(alpha, dc >> 24) << 24);
							}
							if(alpha >= 128) dioBgZ[bgPile + outIdx] = (uint8_t)bg->ZIndex;
						}
						if(bg->ZIndex >= _zBuffer[outIdx]) {
							if(alpha == 255) {
								out[outIdx] = pixelColor | 0xFF000000;
								if(ign2dOn) s_ign2D[outIdx] = bgIgn ? 1 : 0;
							} else {
								uint32_t dstColor = out[outIdx];
								uint32_t invAlpha = 255 - alpha;

								uint32_t s_RB = pixelColor & 0x00FF00FF;
								uint32_t s_AG = (pixelColor >> 8) & 0x00FF00FF;
								uint32_t d_RB = dstColor & 0x00FF00FF;
								uint32_t d_AG = (dstColor >> 8) & 0x00FF00FF;

								uint32_t out_RB = ((s_RB * alpha + d_RB * invAlpha) >> 8) & 0x00FF00FF;
								uint32_t out_AG = ((s_AG * alpha + d_AG * invAlpha) >> 8) & 0x00FF00FF;

								out[outIdx] = out_RB | (out_AG << 8) | 0xFF000000;
								if(ign2dOn) s_ign2D[outIdx] = bgIgn ? 1 : 0;
							}
							_zBuffer[outIdx] = bg->ZIndex;
							if(dioOwnG) { dioOwnG[outIdx] = 0; dioOwnSl[outIdx] = 0; }
						}
					}
				};

				const bool wsExtend = (bg->WsRule == 1) || (bg->WsRule == 0 && bg->TileX);
				if(!bg->TileX && !wsExtend) {
					// Fond non repete : x=0 du PNG au bord de la zone SNES ; les bandes restent noires
					for(uint32_t hdX = wsBandPx; hdX + wsBandPx < hdWidth; hdX++) {
						int pngX = (int)hdX - (int)wsBandPx + lineScrollX;
						if(pngX >= 0 && pngX < bgWidth) blendPixel(pngX, hdX);
					}
				} else {
					// Fond repete : phase calee sur le bord de la zone SNES ; la repetition s'etend dans les bandes
					int currentPngX = ((lineScrollX - (int)wsBandPx) % bgWidth + bgWidth) % bgWidth;

					for(uint32_t hdX = 0; hdX < hdWidth; hdX++) {
						// widescreen off : pas de repetition dans les bandes
						if(!wsExtend && (hdX < wsBandPx || hdX + wsBandPx >= hdWidth)) {
							if(++currentPngX >= bgWidth) currentPngX = 0;
							continue;
						}
						blendPixel(currentPngX, hdX);
						if(++currentPngX >= bgWidth) currentPngX = 0;
					}
				}
			}
		} else {
			const auto& item = tilesToExpand[task.index];
			uint32_t pngWidth = item.Tile->Width * scale;
			uint32_t pngHeight = item.Tile->Height * scale;

			bool doHFlip = item.hFlip && !item.Tile->IsHFlip;
			bool doVFlip = item.vFlip && !item.Tile->IsVFlip;

			// Seules les lignes de la tile situees dans la bande
			int32_t tileBaseY = item.startY * (int32_t)scale;
			int32_t pyStart = std::max<int32_t>(0, (int32_t)bandY0 - tileBaseY);
			int32_t pyEnd = std::min<int32_t>((int32_t)pngHeight, (int32_t)bandY1 - tileBaseY);
			for(int32_t pyi = pyStart; pyi < pyEnd; pyi++) {
				uint32_t py = (uint32_t)pyi;
				for(uint32_t px = 0; px < pngWidth; px++) {

					int32_t screenX = (item.startX * scale) + px;
					int32_t screenY = (item.startY * scale) + py;

					if(screenX < 0 || screenX >= (int32_t)outWidth || screenY < 0 || screenY >= (int32_t)hdHeight) continue;

					uint32_t readX = doHFlip ? (pngWidth - 1 - px) : px;
					uint32_t readY = doVFlip ? (pngHeight - 1 - py) : py;

					uint32_t hdColorFromPng = item.Tile->HdTileData[readY * pngWidth + readX];
					uint32_t alpha = (hdColorFromPng >> 24) & 0xFF;

					if(alpha > 0) {
						uint32_t pixelIndex = screenY * outWidth + screenX;

						if(item.zIndex >= _zBuffer[pixelIndex]) {
							// <3DParticles> : ligne des pieds du sprite (ou rien si une tile de decor le recouvre)
							if(p3Occlusion && alpha >= 128) {
								const bool isSpr = item.oamIndex < 128;
								const int sid = isSpr ? itemSprId(item) : 0;
								const bool front = frontTile(item.Tile) || (isSpr && (frontAll || (frontHud && sprGroupRow[sid] < 0.0f))); // <FrontOf3D>
								s_sprRow[pixelIndex] = front ? kFront : (isSpr ? sprGroupRow[sid] : -1.0f);
								if(slSelfOn) s_slGroup[pixelIndex] = isSpr ? (uint16_t)(sid + 1) : 0;
								if(noReflOn) s_noRefl[pixelIndex] = noReflTile(item.Tile) ? 1 : 0;
							}
							if(reflOn && alpha >= 128 && item.oamIndex < 128) s_reflSpr[pixelIndex] = 1;
							if(maskOn && alpha >= 128) s_noLight[pixelIndex] = (item.oamIndex < 128 && (sprGroupRow[itemSprId(item)] < 0.0f || noLightTile(item.Tile))) ? 1 : 0;
							if(ign2dOn) s_ign2D[pixelIndex] = (alpha >= 128 && ign2dTile(item.Tile)) ? 1 : 0;
							uint32_t finalColor = hdColorFromPng;

							if(alpha == 255) {
								out[pixelIndex] = finalColor | 0xFF000000;
								_zBuffer[pixelIndex] = item.zIndex;
								if(dioOwnG) { dioOwnG[pixelIndex] = item.Tile->DioGroup; dioOwnSl[pixelIndex] = (uint16_t)(item.Tile->DioSprSlot + 1); }
							} else {
								uint32_t dstColor = out[pixelIndex];
								uint32_t invAlpha = 255 - alpha;

								if(dioTrCol) { dioTrCol[pixelIndex] = finalColor; dioTrZ[pixelIndex] = item.zIndex; dioTrG[pixelIndex] = item.Tile->DioGroup; dioTrSl[pixelIndex] = (uint16_t)(item.Tile->DioSprSlot + 1); } // diorama : bord semi-transparent
								uint32_t s_R = (finalColor >> 16) & 0xFF;
								uint32_t s_G = (finalColor >> 8) & 0xFF;
								uint32_t s_B = finalColor & 0xFF;

								uint32_t d_R = (dstColor >> 16) & 0xFF;
								uint32_t d_G = (dstColor >> 8) & 0xFF;
								uint32_t d_B = dstColor & 0xFF;

								uint32_t out_R = ((s_R * alpha) + (d_R * invAlpha)) >> 8;
								uint32_t out_G = ((s_G * alpha) + (d_G * invAlpha)) >> 8;
								uint32_t out_B = ((s_B * alpha) + (d_B * invAlpha)) >> 8;

								out[pixelIndex] = (out_R << 16) | (out_G << 8) | out_B | 0xFF000000;
							}
						}
					}
				}
			}
		}
	}
	// <m7world> floor=off : <m7tiles> HD posees sur le sol APRES le monde 3D (bords anticreneles par-dessus la piste du modele),
	// sauf la ou un objet plus proche est deja dessine (mur, relief, panneau : ligne du sol plus basse a l'ecran que celle de la tile)
	if(!m7TileLine.empty()) {
		SnesHdCmpTimer cmpT(12);
		const float scF = (float)scale;
		const bool sprOk = p3Occlusion && s_sprRow.size() == (size_t)outWidth * hdHeight;
		for(uint32_t yy = bandY0; yy < bandY1 && yy < hdHeight; yy++) {
			const int ly = (int)(yy / scale) - (int)dstY;
			if(ly < 0 || ly >= (int)cropHeight || !m7TileLine[(size_t)ly]) continue;
			const float row = (float)yy / scF - (float)dstY + 0.5f;
			const uint32_t* tc = &s_m7TileCol[(size_t)yy * outWidth];
			for(uint32_t xx = 0; xx < outWidth; xx++) {
				const uint32_t c = tc[xx];
				const uint32_t a8 = c >> 24;
				if(a8 == 0) continue;
				const size_t idx = (size_t)yy * outWidth + xx;
				if(_zBuffer[idx] > kReliefZ) continue; // effets / premier plan
				if(sprOk) { const float sr2 = s_sprRow[idx]; if(sr2 >= 0.0f && sr2 > row + 2.0f) continue; } // objet plus proche
				const uint32_t ia = 255 - a8;
				const uint32_t d = out[idx];
				const uint32_t r = (((c >> 16) & 0xFF) * a8 + ((d >> 16) & 0xFF) * ia + 127) / 255;
				const uint32_t g = (((c >> 8) & 0xFF) * a8 + ((d >> 8) & 0xFF) * ia + 127) / 255;
				const uint32_t b = ((c & 0xFF) * a8 + (d & 0xFF) * ia + 127) / 255;
				out[idx] = 0xFF000000 | (r << 16) | (g << 8) | b;
				if(a8 >= 128 && gpuWorldLit && s_m7WorldPx.size() > idx) s_m7WorldPx[idx] = 0; // eclaire par la passe du filtre (comme la tile)
			}
		}
	}
	};

	_prepAfterMs += msSince(tPrep1);
	_prepSortMs += msSince(tPrep4);
	{
		int nThreads = _pool.Size();
		SnesHdPassTimer tmPass(_passMs[1]);
		if(nThreads <= 1 || hdHeight < 64 || tasks.empty()) {
			composeBand(0, hdHeight);
		} else {
			uint32_t bandH = (hdHeight + nThreads - 1) / nThreads;
			_pool.Run(nThreads, [&](int t) {
				uint32_t b0 = (uint32_t)t * bandH;
				uint32_t b1 = std::min(hdHeight, b0 + bandH);
				if(b0 < b1) composeBand(b0, b1);
			});
		}
	}
	if(gpuMapC) SnesHdGpu::Get().UnmapModels(); // tampons PBO lus par la composition : rendus a OpenGL

	// ====================================================================
	// <2DReflect> : sprites HD au-dessus du sol, refletes en miroir sous le sol (vue de profil, image composee)
	if(reflOn) {
	    const SnesHdReflectInfo& rfl = _framePack->Reflects[0];
	    const float scF = (float)scale;
	    for(uint32_t hy = 0; hy < hdHeight; hy++) {
	        for(uint32_t hx = 0; hx < outWidth; hx++) {
	            const size_t si = (size_t)hy * outWidth + hx;
	            if(!s_reflSpr[si]) continue;
	            const float fl = s_reflFloor[si];
	            if(std::isnan(fl)) continue;
	            const float cy = (float)hy + 0.5f;
	            if(cy >= fl) continue;
	            const float d = fl - cy;
	            float a = rfl.Intensity;
	            if(rfl.Fade > 0.0f) a *= std::max(0.0f, 1.0f - (d / scF) / rfl.Fade);
	            if(a <= 0.0f) continue;
	            const int ty = (int)std::floor(fl + d);
	            if(ty < 0 || ty >= (int)hdHeight) continue;
	            const uint32_t ia = (uint32_t)std::min(256.0f, a * 256.0f);
	            const uint32_t ib = 256 - ia;
	            const uint32_t s = out[si];
	            uint32_t& dd = out[(size_t)ty * outWidth + hx];
	            const uint32_t r = (((s >> 0) & 0xFF) * ia + ((dd >> 0) & 0xFF) * ib) >> 8;
	            const uint32_t g = (((s >> 8) & 0xFF) * ia + ((dd >> 8) & 0xFF) * ib) >> 8;
	            const uint32_t b = (((s >> 16) & 0xFF) * ia + ((dd >> 16) & 0xFF) * ib) >> 8;
	            dd = r | (g << 8) | (b << 16) | 0xFF000000u;
	        }
	    }
	}

	// ====================================================================
	// <m7LiquidBackground> : REFLETS des objets (karts, sprites poses, panneaux, modeles, relief) dans l'eau / la lave
	// Camera stenope a axe horizontal : un point a la hauteur h au-dessus de son pied (ligne g) se reflete
	// a la ligne 2g - y (symetrie exacte par rapport a la ligne des pieds). Passe 1 : chaque pixel d'objet
	// est projete sous ses pieds ; s'il tombe sur du liquide visible (meme Z que le Mode 7, pas d'objet devant),
	// le plus proche (pieds les plus bas) gagne. Passe 2 : melange avec ondulation horizontale et fondu.
	// ====================================================================
	if(liqOn && p3Occlusion && !m7Views.empty()) {
		static std::vector<uint32_t> s_reflCol;
		static std::vector<float> s_reflG;
		const float sc = (float)scale;
		// ligne HD -> vue Mode 7 qui la contient (seulement les vues qui ont du liquide) : un reflet reste dans SA vue
		// (Mario Kart : le kart du haut ne se reflete plus dans l'eau de la carte du bas)
		std::vector<int> rowView(hdHeight, -1);
		for(size_t v = 0; v < m7Views.size(); v++) {
			const SnesHdM7Zone& zn = m7Zones[m7Views[v]];
			bool hasLiq = false;
			// reflectviews= : vue 1 = haut de l'ecran, vue 2 = bas (carte d'ensemble de Mario Kart en 1 joueur)
			for(int y = std::max(0, zn.Y0); y <= zn.Y1 && y < (int)cropHeight; y++) {
				const SnesHdM7LiquidInfo* L = lineLiquid[y];
				// haut / bas d'apres la position de la vue a l'ecran (pas son rang : une vue peut manquer une frame)
				const int screenView = ((zn.AreaY0 + zn.AreaY1) / 2 < (int)cropHeight / 2) ? 0 : 1;
				if(L && (L->ReflectViews == 0 || (L->ReflectViews & (1 << screenView)))) { hasLiq = true; break; }
			}
			if(!hasLiq) continue;
			const int y0 = std::max(0, (zn.AreaY0 + (int)dstY) * (int)scale), y1 = std::min((int)hdHeight - 1, (zn.AreaY1 + 1 + (int)dstY) * (int)scale - 1);
			for(int y = y0; y <= y1; y++) rowView[y] = (int)v;
		}
		s_reflG.assign((size_t)outWidth * hdHeight, -1.0f);
		s_reflCol.resize((size_t)outWidth * hdHeight);
		// passe 1 par paquets de COLONNES (une source et sa cible sont dans la meme colonne : pas de conflit entre coeurs)
		// lignes cibles touchees (une copie par coeur, fusionnees ensuite) : la passe 2 saute les autres
		const int nThr = _pool.Size();
		SnesHdPassTimer tmPass(_passMs[2]);
		std::vector<std::vector<uint8_t>> rowHasT(nThr, std::vector<uint8_t>(hdHeight, 0));
		// demi-cadence : une ligne source sur deux (les trous d'une ligne sont combles par la passe 2)
		auto reflCols = [&](uint32_t x0, uint32_t x1, int ti) {
			std::vector<uint8_t>& rowHas = rowHasT[ti];
			for(uint32_t yy = 0; yy < hdHeight; yy += 2) {
				const int rv = rowView[yy];
				if(rv < 0) continue;
				const float* sprY = &s_sprRow[(size_t)yy * outWidth];
				const uint8_t* noR = noReflOn ? &s_noRefl[(size_t)yy * outWidth] : nullptr;
				for(uint32_t xx = x0; xx < x1; xx++) {
					const float g = sprY[xx];
					if(g < 0.0f || g >= kFront) continue;
					if(noR && noR[xx]) continue; // <NoLiquidReflect>
					const float gH = (g + (float)dstY) * sc;
					const int ty = (int)std::lround(2.0f * gH - (float)yy - 1.0f);
					if(ty <= (int)yy || ty >= (int)hdHeight || rowView[ty] != rv) continue;
					const size_t t = (size_t)ty * outWidth + xx;
					const uint16_t cov = s_liqCov[t];
					if(!(cov & 0xFF) || _zBuffer[t] != (uint8_t)(cov >> 8)) continue; // liquide recouvert (sprite, decor)
					if(s_sprRow[t] >= 0.0f) continue;                                     // objet devant le liquide
					if(g > s_reflG[t]) { s_reflG[t] = g; s_reflCol[t] = out[(size_t)yy * outWidth + xx]; rowHas[ty] = 1; }
				}
			}
		};
		std::vector<uint8_t> rowHas;
		// passe 2 par bandes de LIGNES : melange avec ondulation et fondu
		auto reflRows = [&](uint32_t b0, uint32_t b1) {
			for(uint32_t yy = b0; yy < b1; yy++) {
				if(rowView[yy] < 0) continue;
				if(!rowHas[yy] && !(yy > 0 && rowHas[yy - 1]) && !(yy + 1 < hdHeight && rowHas[yy + 1])) continue;
				const int ry = (int)(yy / scale) - (int)dstY;
				if(ry < 0 || ry >= (int)cropHeight) continue;
				const SnesHdM7LiquidInfo* L = lineLiquid[ry];
				if(!L || L->ObjReflect <= 0) continue;
				uint32_t* row = out + (size_t)yy * outWidth;
				const uint16_t* covRow = &s_liqCov[(size_t)yy * outWidth];
				const float* gRow = &s_reflG[(size_t)yy * outWidth];
				const float fadeHD = std::max(1.0f, L->ReflectFade * sc);
				const float amp = L->Ripple * sc;
				const uint32_t lc = L->Color;
				// ondulation : sin(phase + x * 0.011) par rotation incrementale (pas de sinus par pixel)
				float sn, cs; fastSinCos(liqTime * 2.7f + (float)yy * 0.66f / sc, sn, cs);
				float dS, dC; fastSinCos(0.011f, dS, dC);
				for(uint32_t xx = 0; xx < outWidth; xx++) {
					const float s0 = sn; sn = sn * dC + cs * dS; cs = cs * dC - s0 * dS;
					const uint16_t cov = covRow[xx];
					if(!(cov & 0xFF)) continue;
					const int sx = std::clamp((int)xx + (int)std::lround(s0 * amp), 0, (int)outWidth - 1);
					size_t src = (size_t)yy * outWidth + sx;
					float g = gRow[sx];
					if(g < 0.0f && yy > 0 && s_reflG[src - outWidth] >= 0.0f) { src -= outWidth; g = s_reflG[src]; }
					else if(g < 0.0f && yy + 1 < hdHeight && s_reflG[src + outWidth] >= 0.0f) { src += outWidth; g = s_reflG[src]; }
					if(g < 0.0f) continue;
					const float dist = (float)yy - (g + (float)dstY) * sc;
					const float k = L->ObjReflect * (float)(cov & 0xFF) / 255.0f * std::max(0.0f, 1.0f - dist / fadeHD);
					if(k <= 0.004f) continue;
					const uint32_t rc = s_reflCol[src], c = row[xx];
					// reflet un peu assombri et teinte par le liquide
					const float rr = ((rc >> 16) & 0xFF) * 0.8f + ((lc >> 16) & 0xFF) * 0.2f;
					const float rg = ((rc >> 8) & 0xFF) * 0.8f + ((lc >> 8) & 0xFF) * 0.2f;
					const float rb = (rc & 0xFF) * 0.8f + (lc & 0xFF) * 0.2f;
					const float r = ((c >> 16) & 0xFF) + (rr - ((c >> 16) & 0xFF)) * k;
					const float gg = ((c >> 8) & 0xFF) + (rg - ((c >> 8) & 0xFF)) * k;
					const float b = (c & 0xFF) + (rb - (c & 0xFF)) * k;
					row[xx] = (c & 0xFF000000) | ((uint32_t)(r + 0.5f) << 16) | ((uint32_t)(gg + 0.5f) << 8) | (uint32_t)(b + 0.5f);
				}
			}
		};
		const int nThreads = nThr;
		if(nThreads <= 1) {
			reflCols(0, outWidth, 0);
			rowHas = rowHasT[0];
			reflRows(0, hdHeight);
		} else {
			const uint32_t cw = (outWidth + nThreads - 1) / nThreads;
			_pool.Run(nThreads, [&](int t) { uint32_t a = t * cw, b = std::min(outWidth, a + cw); if(a < b) reflCols(a, b, t); });
			rowHas.assign(hdHeight, 0);
			for(auto& rh : rowHasT) for(uint32_t y = 0; y < hdHeight; y++) rowHas[y] |= rh[y];
			const uint32_t bh = (hdHeight + nThreads - 1) / nThreads;
			_pool.Run(nThreads, [&](int t) { uint32_t a = t * bh, b = std::min(hdHeight, a + bh); if(a < b) reflRows(a, b); });
		}
	}

	// ====================================================================
	// <m7light> / <m7ambient> : ECLAIRAGE de l'image finale (parallele, par bandes)
	// Pixel du sol -> point de la carte (Unproject) ; pixel d'objet pose au sol (sprite, relief,
	// panneau, modele) -> point de sol sous ses pieds (s_sprRow). Couleur x (ambiance + lumieres)
	// + lumieres additives. Le ciel au-dessus de la piste ne recoit que l'ambiance (si sky=1).
	// ====================================================================
	if(lightsOn) {
		auto lightBand = [&](uint32_t b0, uint32_t b1) {
			const int sc = (int)scale;
			std::vector<float> mr(outWidth), mg(outWidth), mb(outWidth), ar(outWidth), ag(outWidth), ab(outWidth), wu(outWidth), wv(outWidth);
			std::vector<char> wok(outWidth);
			std::vector<int> feetHD(outWidth); // -1 = sol ; sinon ligne HD des pieds de l'objet dessine a ce pixel
			std::vector<float> spR(outWidth), spG(outWidth), spB(outWidth); // reflets brillants des materiaux (additifs)
			// <m7material> : pixel de piste avec materiau, toujours visible (meme Z que le Mode 7) ?
			auto matAt = [&](size_t idx, float& nx, float& ny, float& nz, float& rough, float& metal, float& spec) -> bool {
				const uint8_t z = s_matZ[idx];
				if(!z || z != _zBuffer[idx]) return false;
				const uint16_t n = s_matN[idx];
				nx = (float)(int8_t)(n & 0xFF) / 127.0f; ny = (float)(int8_t)(n >> 8) / 127.0f;
				nz = std::sqrt(std::max(0.0025f, 1.0f - nx * nx - ny * ny));
				const uint32_t rm = s_matRM[idx];
				rough = (float)(rm & 0xFF) / 255.0f; metal = (float)((rm >> 8) & 0xFF) / 255.0f; spec = (float)((rm >> 16) & 0xFF) / 64.0f;
				return true;
			};
			// reflet brillant (Blinn-Phong) : L et V normalises, renvoie la force (deja ponderee par la matiere)
			auto specTerm = [](float nx, float ny, float nz, float lx, float ly, float lz, float vx, float vy, float vz, float rough, float metal, float spec) -> float {
				float hx = lx + vx, hy = ly + vy, hz = lz + vz;
				const float hl = std::sqrt(hx * hx + hy * hy + hz * hz); if(hl < 1e-5f) return 0.0f;
				const float nh = (nx * hx + ny * hy + nz * hz) / hl; if(nh <= 0.0f) return 0.0f;
				const float gl = 1.0f - rough;
				const float shin = 4.0f + gl * gl * gl * 180.0f;
				const float p = nh / (shin - shin * nh + nh); // approximation de Schlick de nh^shin (pas de pow par pixel)
				return p * gl * gl * spec * (0.25f + 0.75f * metal) * 1.5f;
			};
			for(size_t v = 0; v < m7Views.size(); v++) {
				const ViewLighting& VL = viewLights[v];
				if(!VL.AmbientOn && VL.Lights.empty() && !matOn) continue;
				const SnesHdM7Zone& zn = m7Zones[m7Views[v]];
				const int areaTop = (zn.AreaY0 + (int)dstY) * sc, zoneTop = (zn.Y0 + (int)dstY) * sc;
				const int areaBot = std::min((int)hdHeight - 1, (zn.AreaY1 + 1 + (int)dstY) * sc - 1);
				const int y0 = std::max((int)b0, areaTop), y1 = std::min((int)b1 - 1, areaBot);
				for(int yy = y0; yy <= y1; yy++) {
					const bool sky = yy < zoneTop;
					// un objet pose au sol (modele, panneau, sprite...) est eclaire depuis le point sous ses pieds :
					// il peut depasser AU-DESSUS de la zone d'une lumiere, et meme de l'horizon
					const float* sprY = p3Occlusion ? &s_sprRow[(size_t)yy * outWidth] : nullptr;
					const uint8_t* worldRow = gpuWorldLit ? &s_m7WorldPx[(size_t)yy * outWidth] : nullptr; // <m7world> deja eclaire par la carte graphique
					bool anyLight = false, anyGround = false;
					int lx0 = (int)outWidth, lx1 = -1;
					for(const LightDraw& d : VL.Lights) {
						if(!sky && yy >= d.Y0 && yy <= d.Y1) anyGround = true;
						if((!sky && yy >= d.Y0 && yy <= d.Y1) || (sprY && yy <= d.Y1)) { anyLight = true; lx0 = std::min(lx0, d.X0); lx1 = std::max(lx1, d.X1); }
					}
					const bool matRow = matOn && !sky && s_matRow[yy];
					if(sky && !VL.Sky && !sprY) continue;
					if(!VL.AmbientOn && !anyLight && !matRow) continue;
					std::fill(mr.begin(), mr.end(), VL.Ar); std::fill(mg.begin(), mg.end(), VL.Ag); std::fill(mb.begin(), mb.end(), VL.Ab);
					std::fill(ar.begin(), ar.end(), 0.0f); std::fill(ag.begin(), ag.end(), 0.0f); std::fill(ab.begin(), ab.end(), 0.0f);
					// materiaux : point de la carte le long de la ligne (exact : une ligne d'ecran = une droite sur la carte)
					double mUa = 0, mVa = 0, mUb = 0, mVb = 0; bool mOk = false;
					if(matRow) {
						std::fill(spR.begin(), spR.end(), 0.0f); std::fill(spG.begin(), spG.end(), 0.0f); std::fill(spB.begin(), spB.end(), 0.0f);
						const double sy = std::clamp(((double)yy + 0.5) / sc - (double)dstY, (double)zn.Y0, (double)zn.Y1);
						mOk = zn.Unproject(0.5 / sc - (double)dstX, sy, mUa, mVa) && zn.Unproject(((double)outWidth - 0.5) / sc - (double)dstX, sy, mUb, mVb);
					}
					if(anyLight) {
						// point de la carte sous chaque pixel de la ligne (calcule une fois)
						const double sy = ((double)yy + 0.5) / sc - (double)dstY;
						for(int xx = lx0; xx <= lx1; xx++) {
							const double sx = ((double)xx + 0.5) / sc - (double)dstX;
							double gRow = sy;
							feetHD[xx] = -1;
							if(sprY && sprY[xx] >= 0.0f && sprY[xx] < kFront) { gRow = sprY[xx] - 0.5 / sc; feetHD[xx] = (int)((sprY[xx] + (float)dstY) * sc) - 1; }
							else if(!anyGround) { wok[xx] = 0; continue; } // ligne hors de toute lumiere : seuls les objets comptent
							gRow = std::clamp(gRow, (double)zn.Y0, (double)zn.Y1);
							double u, w;
							wok[xx] = zn.Unproject(sx, gRow, u, w) ? 1 : 0;
							wu[xx] = (float)u; wv[xx] = (float)w;
						}
						for(const LightDraw& d : VL.Lights) {
							if(yy > d.Y1) continue;
							const bool groundRow = !sky && yy >= d.Y0;
							if(!groundRow && !sprY) continue;
							const float h2 = d.H * d.H;
							for(int xx = d.X0; xx <= d.X1; xx++) {
								if(!wok[xx]) continue;
								if(worldRow && worldRow[xx]) continue; // modele eclaire par la carte graphique (vraie position, faces)
								const int fr = feetHD[xx];
								if(fr < 0 ? !groundRow : (fr < d.Y0 || fr > d.Y1 + 2)) continue;
								const float du = wu[xx] - d.U, dv = wv[xx] - d.V;
								const float d2 = du * du + dv * dv + h2;
								if(d2 >= d.R2) continue;
								float a = 1.0f - d2 * d.InvR2; a *= a;
								if(matRow && fr < 0) {
									// materiau : orientation du pixel par rapport a la lumiere (rapport au sol plat) + reflet brillant
									float nx, ny, nz, rgh, mtl, spc;
									const size_t idx = (size_t)yy * outWidth + xx;
									if(matAt(idx, nx, ny, nz, rgh, mtl, spc)) {
										float lx = d.U - wu[xx], ly = d.V - wv[xx], lz = d.H;
										const float il = 1.0f / std::sqrt(lx * lx + ly * ly + lz * lz + 1e-4f); lx *= il; ly *= il; lz *= il;
										const float ratio = std::clamp((nx * lx + ny * ly + nz * lz) / std::max(0.05f, lz), 0.0f, 3.0f);
										if(spc > 0 && d.Cr + d.Cg + d.Cb > 0) {
											float vx = (float)zn.Cx - wu[xx], vy = (float)zn.Cy - wv[xx], vz = (float)zn.Height;
											const float iv = 1.0f / std::sqrt(vx * vx + vy * vy + vz * vz + 1e-4f); vx *= iv; vy *= iv; vz *= iv;
											const float st = specTerm(nx, ny, nz, lx, ly, lz, vx, vy, vz, rgh, mtl, spc) * a * 255.0f;
											spR[xx] += d.Cr * st; spG[xx] += d.Cg * st; spB[xx] += d.Cb * st;
										}
										a *= ratio;
									}
								}
								if(d.Group >= 0 && slSelfOn) { const uint16_t g = s_slGroup[(size_t)yy * outWidth + xx]; if(g && slRep[g - 1] == d.Group) a *= d.Self; } // le sprite qui porte la lumiere
								if(d.Add) { ar[xx] += d.Cr * a * 255.0f; ag[xx] += d.Cg * a * 255.0f; ab[xx] += d.Cb * a * 255.0f; }
								else { mr[xx] += d.Cr * a; mg[xx] += d.Cg * a; mb[xx] += d.Cb * a; }
							}
						}
					}
					const int ax0 = (VL.AmbientOn || matRow) ? 0 : lx0, ax1 = (VL.AmbientOn || matRow) ? (int)outWidth - 1 : lx1;
					uint32_t* row = out + (size_t)yy * outWidth;
					const uint8_t* noL = &s_noLight[(size_t)yy * outWidth];
					for(int xx = ax0; xx <= ax1; xx++) {
						// sprites hors du sol (HUD, objets dans le ciel) et <NoLightFXOnSprite> : ni ambiance ni lumiere
						// (masque HD : seulement les pixels reellement dessines, pas tout le rectangle de la tile SNES)
						if(noL[xx]) continue;
						if(sky && !(sprY && sprY[xx] >= 0.0f && sprY[xx] < kFront)) {
							if(!VL.Sky) continue;                       // ciel sans ambiance
							if(!VL.AmbientOn) continue;                 // ciel : pas de lumiere ponctuelle
						}
						const uint32_t c = row[xx];
						float kr = mr[xx], kg = mg[xx], kb = mb[xx], er = ar[xx], eg = ag[xx], eb = ab[xx];
						float nx, ny, nz, rgh, mtl, spc;
						if(matDebugLight && matRow) {
							// debug=light : gris = eclairage du soleil (128 = sol plat), rouge = point de carte introuvable,
							// bleu = materiau recouvert (Z different), pixel inchange = pas de materiau
							const size_t di = (size_t)yy * outWidth + xx;
							if(s_matZ[di]) {
								if(!matAt(di, nx, ny, nz, rgh, mtl, spc)) row[xx] = 0xFF2040FF;
								else if(!mOk) row[xx] = 0xFFFF2020;
								else {
									const float sd = std::max(0.0f, 1.0f + VL.SunI * ((nx * VL.Sx + ny * VL.Sy + nz * VL.Sz) - VL.Sz));
									const uint32_t g8 = (uint32_t)std::clamp(sd * 128.0f, 0.0f, 255.0f);
									row[xx] = 0xFF000000 | (g8 << 16) | (g8 << 8) | g8;
								}
							}
							continue;
						}
						if(matRow && mOk && matAt((size_t)yy * outWidth + xx, nx, ny, nz, rgh, mtl, spc)) {
							// soleil : le relief des materiaux s'eclaire / s'assombrit selon son orientation (sol plat inchange)
							const float sunDiff = std::max(0.0f, 1.0f + VL.SunI * ((nx * VL.Sx + ny * VL.Sy + nz * VL.Sz) - VL.Sz));
							kr = VL.Ar * sunDiff + (kr - VL.Ar); kg = VL.Ag * sunDiff + (kg - VL.Ag); kb = VL.Ab * sunDiff + (kb - VL.Ab);
							if(spc > 0 && VL.SunI > 0) {
								const float f = ((float)xx + 0.5f) / (float)outWidth;
								const float pu = (float)(mUa + (mUb - mUa) * f), pv = (float)(mVa + (mVb - mVa) * f);
								float vx = (float)zn.Cx - pu, vy = (float)zn.Cy - pv, vz = (float)zn.Height;
								const float iv = 1.0f / std::sqrt(vx * vx + vy * vy + vz * vz + 1e-4f); vx *= iv; vy *= iv; vz *= iv;
								const float st = specTerm(nx, ny, nz, VL.Sx, VL.Sy, VL.Sz, vx, vy, vz, rgh, mtl, spc) * VL.SunI * std::min(1.0f, VL.Ar + 0.2f);
								spR[xx] += VL.SunR * st; spG[xx] += VL.SunG * st; spB[xx] += VL.SunB * st;
							}
							// metal : reflets teintes par la couleur de la surface
							const float tr = 1.0f + (((c >> 16) & 0xFF) / 255.0f - 1.0f) * mtl, tg = 1.0f + (((c >> 8) & 0xFF) / 255.0f - 1.0f) * mtl, tb = 1.0f + ((c & 0xFF) / 255.0f - 1.0f) * mtl;
							er += spR[xx] * tr; eg += spG[xx] * tg; eb += spB[xx] * tb;
							if(matEmisOn) { const uint32_t em = s_matEm[(size_t)yy * outWidth + xx]; er += (float)((em >> 16) & 0xFF); eg += (float)((em >> 8) & 0xFF); eb += (float)(em & 0xFF); }
						}
						const float r = std::clamp(((c >> 16) & 0xFF) * std::max(0.0f, kr) + er, 0.0f, 255.0f);
						const float g = std::clamp(((c >> 8) & 0xFF) * std::max(0.0f, kg) + eg, 0.0f, 255.0f);
						const float b = std::clamp((c & 0xFF) * std::max(0.0f, kb) + eb, 0.0f, 255.0f);
						row[xx] = (c & 0xFF000000) | ((uint32_t)(r + 0.5f) << 16) | ((uint32_t)(g + 0.5f) << 8) | (uint32_t)(b + 0.5f);
					}
				}
			}
		};
		int nThreads = _pool.Size();
		SnesHdPassTimer tmPass(_passMs[3]);
		if(nThreads <= 1 || hdHeight < 64) {
			lightBand(0, hdHeight);
		} else {
			uint32_t bandH = (hdHeight + nThreads - 1) / nThreads;
			_pool.Run(nThreads, [&](int t) {
				uint32_t b0 = (uint32_t)t * bandH, b1 = std::min(hdHeight, b0 + bandH);
				if(b0 < b1) lightBand(b0, b1);
			});
		}
	}

	// ====================================================================
	// <SpriteLight> glow / halo : LUEUR PROPRE des sprites (apres l'eclairage, avant le brouillard)
	// Pixels du porteur (s_slGroup -> slRep) : + couleur x glow, meme s'ils sont exclus de l'eclairage
	// (HUD / en l'air : Lakitu). Halo : degrade additif autour du rectangle des tiles, sauf sur le HUD (<FrontOf3D>).
	// ====================================================================
	if(!slGlows.empty() && slSelfOn) {
		for(const SlGlow& gw : slGlows) {
			const int hp = (int)std::ceil(gw.HaloPx);
			const int x0 = std::max(0, gw.X0 - hp), x1 = std::min((int)outWidth - 1, gw.X1 + hp);
			const int y0 = std::max(0, gw.Y0 - hp), y1 = std::min((int)hdHeight - 1, gw.Y1 + hp);
			const float kOwn = gw.Glow * 0.8f, kHalo = (gw.Glow > 0 ? gw.Glow : 1.0f) * 0.55f;
			const float hcx = (gw.X0 + gw.X1 + 1) * 0.5f, hcy = (gw.Y0 + gw.Y1 + 1) * 0.5f;
			const float hrx = (gw.X1 - gw.X0 + 1) * 0.5f + gw.HaloPx, hry = (gw.Y1 - gw.Y0 + 1) * 0.5f + gw.HaloPx;
			for(int yy = y0; yy <= y1; yy++) {
				uint32_t* row = out + (size_t)yy * outWidth;
				const uint16_t* grp = &s_slGroup[(size_t)yy * outWidth];
				const float* spr = p3Occlusion ? &s_sprRow[(size_t)yy * outWidth] : nullptr;
				for(int xx = x0; xx <= x1; xx++) {
					float k;
					const uint16_t g = grp[xx];
					if(g && slRep[g - 1] == gw.Group) {
						if(kOwn <= 0) continue;
						k = kOwn;
					} else {
						if(hp <= 0) continue;
						if(spr && spr[xx] >= kFront) continue; // HUD garde devant
						// degrade radial (ellipse : demi-taille du sprite + halo), pas de bloc rectangulaire
						const float dx = ((float)xx + 0.5f - hcx) / hrx, dy = ((float)yy + 0.5f - hcy) / hry;
						const float d = std::sqrt(dx * dx + dy * dy);
						if(d >= 1.0f) continue;
						k = (1.0f - d) * (1.0f - d) * kHalo;
					}
					const uint32_t c = row[xx];
					const float r = std::min(255.0f, ((c >> 16) & 0xFF) + gw.R * k), gg = std::min(255.0f, ((c >> 8) & 0xFF) + gw.G * k), b = std::min(255.0f, (c & 0xFF) + gw.B * k);
					row[xx] = (c & 0xFF000000) | ((uint32_t)r << 16) | ((uint32_t)gg << 8) | (uint32_t)b;
				}
			}
		}
	}

	// ====================================================================
	// <m7Effect> fog / magicfog / clouds : passe ATMOSPHERE (parallele, par bandes)
	// Pixel du sol -> point de la carte + distance ; objets poses au sol -> point sous leurs pieds.
	// Bruit de valeur (table 256 x 256) : nappes de brouillard, lueur magique, nuages et leurs ombres.
	// ====================================================================
	static float s_noiseTab[256 * 256];
	static bool s_noiseInit = false;
	if(!s_noiseInit) {
		uint32_t r = 0x6A09E667;
		for(float& n : s_noiseTab) { r ^= r << 13; r ^= r >> 17; r ^= r << 5; n = (float)(r & 0xFFFF) / 65535.0f; }
		s_noiseInit = true;
	}
	// bruit periodique en x (periode px cases) : le ciel fait le tour complet sans couture
	auto vnoise = [](float x, float y, int px) -> float {
		const float fxl = std::floor(x), fyl = std::floor(y);
		const float tx = x - fxl, ty = y - fyl;
		const float sx = tx * tx * (3 - 2 * tx), sy = ty * ty * (3 - 2 * ty);
		int ix = (int)fxl, iy = (int)fyl;
		int x0 = px > 0 ? ((ix % px) + px) % px : (ix & 255), x1 = px > 0 ? (x0 + 1) % px : ((ix + 1) & 255);
		x0 &= 255; x1 &= 255;
		const int y0 = iy & 255, y1 = (iy + 1) & 255;
		const float a = s_noiseTab[y0 * 256 + x0], b = s_noiseTab[y0 * 256 + x1], c = s_noiseTab[y1 * 256 + x0], d = s_noiseTab[y1 * 256 + x1];
		return a + (b - a) * sx + (c - a) * sy + (a - b - c + d) * sx * sy;
	};
	auto fbm = [&](float x, float y, int px) -> float {
		return 0.62f * vnoise(x, y, px) + 0.38f * vnoise(x * 2.0f + 17.3f, y * 2.0f + 5.1f, px > 0 ? px * 2 : 0);
	};
	auto smooth01 = [](float e0, float e1, float x) { float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f); return t * t * (3 - 2 * t); };
	if(atmoOn) {
		const float tA = (float)_framePack->ScreenInfo.FrameNumber / 60.0f;
		// Chaque effet = transformation affine de la couleur (c' = c x M + A) : on combine tous les effets
		// d'un point en un seul (M, A) par canal. Calcul sur une GRILLE de kS x kS pixels HD puis
		// interpolation (le brouillard varie lentement) ; les objets poses au sol sont calcules au pixel.
		struct AtmoMA { float M[3], A[3]; };
		auto evalPoint = [&](const std::vector<AtmoFx>& list, const SnesHdM7Zone& zn, bool sky, float skyRel, double colAng, double skyRows,
			float u, float v, float D, AtmoMA& o) {
			o.M[0] = o.M[1] = o.M[2] = 1.0f; o.A[0] = o.A[1] = o.A[2] = 0.0f;
			auto lerpTo = [&](float k, float cr, float cg, float cb) { // c' = c (1-k) + col k
				const float col[3] = { cr, cg, cb };
				for(int i = 0; i < 3; i++) { o.M[i] *= 1.0f - k; o.A[i] = o.A[i] * (1.0f - k) + col[i] * k; }
			};
			auto ch = [](uint32_t cc, int sh) { return (float)((cc >> sh) & 0xFF); };
			for(const AtmoFx& Af : list) {
				const SnesHdM7EffectInfo& fx = *Af.Fx;
				float regionW = 1.0f;
				if(!sky && fx.Region > 0) {
					const float du = u - (float)Af.Cu, dv = v - (float)Af.Cv;
					const float d2 = du * du + dv * dv;
					if(d2 >= fx.Region * fx.Region) continue;
					regionW = std::clamp((fx.Region - std::sqrt(d2)) / (fx.Region * 0.3f), 0.0f, 1.0f);
				}
				if(fx.Type == 2) { // brouillard
					float f;
					if(sky) {
						if(fx.Region > 0) continue;
						f = fx.Density * fx.SkyAmount * (1.0f - 0.5f * skyRel);
					} else {
						const float fd = std::clamp((D - fx.FogStart) / std::max(1.0f, fx.FogEnd - fx.FogStart), 0.0f, 1.0f) * fx.Density;
						float fn = 0;
						if(fx.Patches > 0) {
							const float n = fbm((u + tA * fx.WindX) / fx.NoiseScale, (v + tA * fx.WindY) / fx.NoiseScale, 0);
							fn = fx.Patches * smooth01(0.35f, 0.85f, n);
						}
						f = std::clamp(fd + (1.0f - fd) * fn * 0.75f, 0.0f, 1.0f) * regionW;
					}
					if(f > 0.001f) lerpTo(f, ch(fx.Color0, 16), ch(fx.Color0, 8), ch(fx.Color0, 0));
				} else if(fx.Type == 3) { // brume magique lumineuse (additive)
					if(sky) continue;
					const float n = fbm((u + tA * fx.WindX) / fx.NoiseScale, (v + tA * fx.WindY) / fx.NoiseScale, 0);
					const float pulse = 0.75f + 0.25f * std::sin(6.2831853f * fx.Pulse * tA + n * 4.0f);
					const float gl = fx.Intensity * fx.Patches * smooth01(0.3f, 0.85f, n) * regionW * pulse;
					if(gl <= 0.001f) continue;
					const float m = 0.5f + 0.5f * std::sin(tA * 0.7f + n * 6.0f);
					o.A[0] += (ch(fx.Color0, 16) + (ch(fx.Color1, 16) - ch(fx.Color0, 16)) * m) * gl;
					o.A[1] += (ch(fx.Color0, 8) + (ch(fx.Color1, 8) - ch(fx.Color0, 8)) * m) * gl;
					o.A[2] += (ch(fx.Color0, 0) + (ch(fx.Color1, 0) - ch(fx.Color0, 0)) * m) * gl;
				} else if(fx.Type == 5) { // nuages
					if(sky) {
						if(fx.SkyAmount <= 0 || skyRel > fx.SkyHeight) continue;
						// direction du regard de la colonne (angle sur la carte) : les nuages sont "a l'infini",
						// ils ne dependent que de cet angle -> stables quand la camera avance, tournent avec elle
						const int nc = std::clamp((int)std::lround(5000.0 / fx.NoiseScale), 4, 128); // cellules de bruit sur un tour
						const float su = (float)(colAng * (1.0 / 6.2831853) * nc) + tA * fx.WindX * 0.002f * nc;
						const float sv = (float)skyRows / (float)(fx.NoiseScale * 0.12f);
						const float n = fbm(su, sv, nc);
						float cov = smooth01(1.0f - fx.Coverage - 0.12f, 1.0f - fx.Coverage + 0.12f, n);
						cov *= std::clamp(skyRel * 6.0f, 0.0f, 1.0f) * std::clamp((fx.SkyHeight - skyRel) * 8.0f, 0.0f, 1.0f) * fx.SkyAmount;
						const float shade = 0.82f + 0.18f * n;
						if(cov > 0.001f) lerpTo(cov * 0.9f, ch(fx.Color0, 16) * shade, ch(fx.Color0, 8) * shade, ch(fx.Color0, 0) * shade);
					} else if(fx.Shadow > 0) {
						const float n = fbm((u + tA * fx.WindX) / fx.NoiseScale, (v + tA * fx.WindY) / fx.NoiseScale, 0);
						const float k = 1.0f - fx.Shadow * smooth01(1.0f - fx.Coverage - 0.12f, 1.0f - fx.Coverage + 0.12f, n) * regionW;
						for(int i = 0; i < 3; i++) { o.M[i] *= k; o.A[i] *= k; }
					}
				}
			}
		};
		// cap de chaque vue LISSE d'une frame a l'autre (la camera reconstruite tremble un peu) : ciel stable
		static double s_cloudHead[8]; static bool s_cloudHeadOk[8] = {};
		std::vector<double> viewHead(m7Views.size()), viewSide(m7Views.size());
		for(size_t v = 0; v < m7Views.size(); v++) {
			const SnesHdM7Zone& zn = m7Zones[m7Views[v]];
			const double h = std::atan2(zn.Fy, zn.Fx);
			viewSide[v] = (zn.Fx * zn.Ry - zn.Fy * zn.Rx) >= 0 ? 1.0 : -1.0;
			if(v >= 8) { viewHead[v] = h; continue; }
			if(!s_cloudHeadOk[v]) { s_cloudHead[v] = h; s_cloudHeadOk[v] = true; }
			else {
				const double d = std::remainder(h - s_cloudHead[v], 6.283185307179586);
				s_cloudHead[v] = std::abs(d) > 0.35 ? h : s_cloudHead[v] + d * 0.35; // virage brusque / changement de vue : suit tout de suite
			}
			viewHead[v] = s_cloudHead[v];
		}
		const int kS = 4; // pas de la grille (pixels HD)
		auto atmoBand = [&](uint32_t b0, uint32_t b1) {
			const int sc = (int)scale;
			const int nx = ((int)outWidth - 1) / kS + 2;
			std::vector<AtmoMA> rowA(nx), rowB(nx), rowC(nx), cacheMA(outWidth);
			std::vector<double> colAngle(nx);
			std::vector<float> cacheFeet(outWidth); // objets : meme ligne des pieds dans une colonne -> meme resultat
			for(size_t v = 0; v < m7Views.size(); v++) {
				const std::vector<AtmoFx>& list = atmoLists[v];
				if(list.empty()) continue;
				const SnesHdM7Zone& zn = m7Zones[m7Views[v]];
				const int areaTop = (zn.AreaY0 + (int)dstY) * sc, zoneTop = (zn.Y0 + (int)dstY) * sc;
				const int areaBot = std::min((int)hdHeight - 1, (zn.AreaY1 + 1 + (int)dstY) * sc - 1);
				const int y0 = std::max((int)b0, areaTop), y1 = std::min((int)b1 - 1, areaBot);
				if(y0 > y1) continue;
				// angle du regard de chaque colonne de la grille (pour les nuages du ciel)
				for(int j = 0; j < nx; j++) {
					const int xx = std::min((int)outWidth - 1, j * kS);
					const double k = (((double)xx + 0.5) / sc - (double)dstX - zn.AxisX) / std::max(1.0, zn.Focal);
					colAngle[j] = viewHead[v] + viewSide[v] * std::atan(k);
				}
				std::fill(cacheFeet.begin(), cacheFeet.end(), -1e9f);
				auto skyRelOf = [&](int yy) { return (float)(zoneTop - yy) / (float)std::max(1, zoneTop - areaTop); };
				// une ligne de la grille : points tous les kS pixels ; au sol, point de carte interpole lineairement
				// le long de la ligne (exact : une ligne d'ecran = une droite sur la carte)
				auto evalRow = [&](int yy, std::vector<AtmoMA>& dst) {
					const bool sky = yy < zoneTop;
					const float sr = sky ? skyRelOf(yy) : 0.0f;
					const double sy = ((double)yy + 0.5) / sc - (double)dstY;
					double ua = 0, va = 0, ub = 0, vb = 0; bool okA = false, okB = false;
					const double xa = 0.5 / sc - (double)dstX, xb = ((double)outWidth - 0.5) / sc - (double)dstX;
					if(!sky) {
						const double g = std::clamp(sy, (double)zn.Y0, (double)zn.Y1);
						okA = zn.Unproject(xa, g, ua, va); okB = zn.Unproject(xb, g, ub, vb);
					}
					for(int j = 0; j < nx; j++) {
						const int xx = std::min((int)outWidth - 1, j * kS);
						const double sx = ((double)xx + 0.5) / sc - (double)dstX;
						float u = 0, w = 0, D = 0;
						if(!sky) {
							if(okA && okB) {
								const double f = (sx - xa) / (xb - xa);
								u = (float)(ua + (ub - ua) * f); w = (float)(va + (vb - va) * f);
							} else {
								double uu, ww;
								if(!zn.Unproject(sx, std::clamp(sy, (double)zn.Y0, (double)zn.Y1), uu, ww)) { dst[j] = { { 1, 1, 1 }, { 0, 0, 0 } }; continue; }
								u = (float)uu; w = (float)ww;
							}
							D = (float)zn.DepthOf(u, w);
						}
						evalPoint(list, zn, sky, sr, sky ? colAngle[j] : 0.0, (double)(zoneTop - yy) / sc, u, w, D, dst[j]);
					}
				};
				int curK0 = -1000000, curK1 = -1000000;
				std::vector<AtmoMA>* pK0 = &rowA; std::vector<AtmoMA>* pK1 = &rowB;
				for(int yy = y0; yy <= y1; yy++) {
					const bool sky = yy < zoneTop;
					// lignes de grille encadrantes (meme cote de l'horizon que la ligne courante, sinon calcul direct)
					const int k0 = (yy - areaTop) / kS;
					int g0 = areaTop + k0 * kS, g1 = std::min(areaBot, g0 + kS);
					const std::vector<AtmoMA>* A0; const std::vector<AtmoMA>* A1; float fy;
					if(((g0 < zoneTop) != sky) || ((g1 < zoneTop) != sky) || g1 == g0) {
						evalRow(yy, rowC); A0 = A1 = &rowC; fy = 0;
					} else {
						if(curK0 != g0) {
							if(curK1 == g0) { std::swap(pK0, pK1); curK0 = g0; curK1 = -1000000; }
							else { evalRow(g0, *pK0); curK0 = g0; }
						}
						if(curK1 != g1) { evalRow(g1, *pK1); curK1 = g1; }
						A0 = pK0; A1 = pK1; fy = (float)(yy - g0) / (float)(g1 - g0);
					}
					uint32_t* row = out + (size_t)yy * outWidth;
					const uint8_t* noL = maskOn ? &s_noLight[(size_t)yy * outWidth] : nullptr;
					const float* sprRowY = p3Occlusion ? &s_sprRow[(size_t)yy * outWidth] : nullptr; // objets au sol, meme au-dessus de l'horizon
					for(int xx = 0; xx < (int)outWidth; xx++) {
						if(noL && noL[xx]) continue;
						AtmoMA ma;
						if(sprRowY && sprRowY[xx] >= 0.0f && sprRowY[xx] < kFront) {
							// objet pose au sol : point de la carte sous ses pieds (calcul exact, garde par colonne)
							if(cacheFeet[xx] != sprRowY[xx]) {
								const double sx = ((double)xx + 0.5) / sc - (double)dstX;
								const double g = std::clamp((double)sprRowY[xx] - 0.5 / sc, (double)zn.Y0, (double)zn.Y1);
								double uu, ww;
								if(!zn.Unproject(sx, g, uu, ww)) { cacheMA[xx] = { { 1, 1, 1 }, { 0, 0, 0 } }; }
								else evalPoint(list, zn, false, 0.0f, 0.0, 0.0, (float)uu, (float)ww, (float)zn.DepthOf(uu, ww), cacheMA[xx]);
								cacheFeet[xx] = sprRowY[xx];
							}
							ma = cacheMA[xx];
						} else {
							const int j = xx / kS;
							const float fx = (float)(xx - j * kS) / (float)kS;
							const AtmoMA& a = (*A0)[j]; const AtmoMA& b = (*A0)[j + 1];
							const AtmoMA& c = (*A1)[j]; const AtmoMA& d = (*A1)[j + 1];
							for(int i = 0; i < 3; i++) {
								const float mt = a.M[i] + (b.M[i] - a.M[i]) * fx, mb = c.M[i] + (d.M[i] - c.M[i]) * fx;
								const float at = a.A[i] + (b.A[i] - a.A[i]) * fx, ab = c.A[i] + (d.A[i] - c.A[i]) * fx;
								ma.M[i] = mt + (mb - mt) * fy; ma.A[i] = at + (ab - at) * fy;
							}
						}
						const uint32_t c = row[xx];
						const float r = ((c >> 16) & 0xFF) * ma.M[0] + ma.A[0];
						const float g = ((c >> 8) & 0xFF) * ma.M[1] + ma.A[1];
						const float b = (c & 0xFF) * ma.M[2] + ma.A[2];
						row[xx] = (c & 0xFF000000) | ((uint32_t)std::clamp(r + 0.5f, 0.0f, 255.0f) << 16) | ((uint32_t)std::clamp(g + 0.5f, 0.0f, 255.0f) << 8) | (uint32_t)std::clamp(b + 0.5f, 0.0f, 255.0f);
					}
				}
			}
		};
		int nThreads = _pool.Size();
		SnesHdPassTimer tmPass(_passMs[4]);
		if(nThreads <= 1 || hdHeight < 64) {
			atmoBand(0, hdHeight);
		} else {
			uint32_t bandH = (hdHeight + nThreads - 1) / nThreads;
			_pool.Run(nThreads, [&](int t) {
				uint32_t b0 = (uint32_t)t * bandH, b1 = std::min(hdHeight, b0 + bandH);
				if(b0 < b1) atmoBand(b0, b1);
			});
		}
	}

	// ====================================================================
	// <m7Effect> flare : REFLETS DE LENTILLE (sequentiel, additif)
	// Visibilite = part de 5 x 5 echantillons autour de la source non caches (objet plus proche,
	// HUD...), lissee d'une frame a l'autre ; halo + trainee + reflets le long de la ligne source -> centre.
	// ====================================================================
	if(flareOn) {
		auto addGlow = [&](float cx, float cy, float rad, float cr, float cg, float cb, float inten, bool ring, int clipY0, int clipY1) {
			if(rad < 1.0f || inten <= 0.002f) return;
			const int x0 = std::max(0, (int)std::floor(cx - rad)), x1 = std::min((int)outWidth - 1, (int)std::ceil(cx + rad));
			const int y0 = std::max(clipY0, (int)std::floor(cy - rad)), y1 = std::min(clipY1, (int)std::ceil(cy + rad));
			for(int yy = y0; yy <= y1; yy++) {
				uint32_t* row = out + (size_t)yy * outWidth;
				const uint8_t* noL = maskOn ? &s_noLight[(size_t)yy * outWidth] : nullptr;
				for(int xx = x0; xx <= x1; xx++) {
					if(noL && noL[xx]) continue;
					const float dx = ((float)xx + 0.5f - cx) / rad, dy = ((float)yy + 0.5f - cy) / rad;
					const float d = std::sqrt(dx * dx + dy * dy);
					if(d >= 1.0f) continue;
					float k;
					if(ring) { const float e = (d - 0.8f) / 0.12f; k = std::exp(-e * e); }
					else { k = (1.0f - d); k *= k; }
					k *= inten * 255.0f;
					const uint32_t c = row[xx];
					const float r = std::min(255.0f, ((c >> 16) & 0xFF) + cr * k), g = std::min(255.0f, ((c >> 8) & 0xFF) + cg * k), b = std::min(255.0f, (c & 0xFF) + cb * k);
					row[xx] = (c & 0xFF000000) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
				}
			}
		};
		for(size_t v = 0; v < m7Views.size(); v++) {
			const SnesHdM7Zone& zn = m7Zones[m7Views[v]];
			const int sc = (int)scale;
			const int areaTop = (zn.AreaY0 + (int)dstY) * sc, zoneTop = (zn.Y0 + (int)dstY) * sc;
			const int areaBot = std::min((int)hdHeight - 1, (zn.AreaY1 + 1 + (int)dstY) * sc - 1);
			const float ccx = (float)outWidth * 0.5f, ccy = (float)(areaTop + areaBot) * 0.5f;
			for(FlareFx& F : flareLists[v]) {
				SnesHdM7EffectInfo& fx = *F.Fx;
				float target = 0;
				if(F.Visible && F.Sx >= 0 && F.Sx < (float)outWidth && F.Sy >= (float)areaTop && F.Sy <= (float)areaBot) {
					int clear = 0, total = 0;
					for(int j = -2; j <= 2; j++) for(int i = -2; i <= 2; i++) {
						const int xx = (int)F.Sx + i * sc, yy = (int)F.Sy + j * sc;
						total++;
						if(xx < 0 || xx >= (int)outWidth || yy < areaTop || yy > areaBot) continue;
						const size_t idx = (size_t)yy * outWidth + xx;
						if(maskOn && s_noLight[idx]) continue;                       // HUD devant
						if(fx.Sun && yy >= zoneTop) continue;                         // soleil sous l'horizon
						if(p3Occlusion) {
							const float s2 = s_sprRow[idx];
							if(s2 >= 0.0f && (fx.Sun || s2 > F.GroundRow + 0.25f)) continue; // objet plus proche
						}
						clear++;
					}
					target = total ? (float)clear / (float)total : 0.0f;
				}
				float& vis = fx.FlareVis[F.Key];
				vis += (target - vis) * 0.35f;
				if(vis < 0.01f || !F.Visible) continue;
				const float cr = ((fx.Color0 >> 16) & 0xFF) / 255.0f, cg = ((fx.Color0 >> 8) & 0xFF) / 255.0f, cb = (fx.Color0 & 0xFF) / 255.0f;
				const float R = fx.FlareSize * (float)sc;
				const float inten = fx.Intensity * vis;
				addGlow(F.Sx, F.Sy, R, cr, cg, cb, inten, false, areaTop, areaBot);
				addGlow(F.Sx, F.Sy, R * 0.35f, 1.0f, 1.0f, 1.0f, inten * 0.8f, false, areaTop, areaBot);
				if(fx.Streak > 0) {
					// trainee horizontale fine
					const float half = R * 3.0f, th = std::max(1.0f, R * 0.05f);
					const int x0 = std::max(0, (int)(F.Sx - half)), x1 = std::min((int)outWidth - 1, (int)(F.Sx + half));
					const int y0 = std::max(areaTop, (int)(F.Sy - th * 2)), y1 = std::min(areaBot, (int)(F.Sy + th * 2));
					for(int yy = y0; yy <= y1; yy++) {
						uint32_t* row = out + (size_t)yy * outWidth;
						const float fy = 1.0f - std::min(1.0f, std::abs((float)yy + 0.5f - F.Sy) / (th * 2));
						for(int xx = x0; xx <= x1; xx++) {
							if(maskOn && s_noLight[(size_t)yy * outWidth + xx]) continue;
							const float fxv = 1.0f - std::abs((float)xx + 0.5f - F.Sx) / half;
							const float k = fx.Streak * inten * fxv * fxv * fy * 160.0f;
							const uint32_t c = row[xx];
							const float r = std::min(255.0f, ((c >> 16) & 0xFF) + cr * k), g = std::min(255.0f, ((c >> 8) & 0xFF) + cg * k), b = std::min(255.0f, (c & 0xFF) + cb * k);
							row[xx] = (c & 0xFF000000) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
						}
					}
				}
				if(fx.Ghosts > 0) {
					static const float kG[5][6] = { // position sur la ligne, taille, r, g, b, anneau
						{ 0.55f, 0.20f, 1.0f, 0.6f, 0.3f, 0 }, { 0.90f, 0.10f, 0.4f, 1.0f, 0.5f, 0 }, { 1.25f, 0.32f, 0.5f, 0.6f, 1.0f, 1 },
						{ 1.60f, 0.14f, 1.0f, 0.4f, 0.8f, 0 }, { 2.10f, 0.45f, 0.4f, 0.9f, 1.0f, 1 } };
					for(const auto& gh : kG) {
						const float gx = F.Sx + (ccx - F.Sx) * gh[0], gy = F.Sy + (ccy - F.Sy) * gh[0];
						addGlow(gx, gy, R * gh[1] * 2.0f, gh[2] * cr, gh[3] * cg, gh[4] * cb, 0.18f * fx.Ghosts * inten, gh[5] > 0.5f, areaTop, areaBot);
					}
				}
			}
		}
	}

	// ====================================================================
	// <m7CameraDebug> : reperes de controle de la camera Mode 7 reconstruite
	//  - poteaux plantes tous les 64 texels de la carte (pied rouge, sommet cyan, 24 texels de haut) :
	//    ils doivent rester colles au decor et verticaux, meme en virage ;
	//  - ligne magenta : horizon calcule ; croix blanche : axe de la camera.
	// ====================================================================
	if(m7DebugOn) {
		const int thick = std::max(1, (int)scale / 2);
		auto fillRect = [&](int x0, int y0, int x1, int y1, uint32_t c, int cy0, int cy1) {
			x0 = std::max(x0, 0); x1 = std::min(x1, (int)outWidth - 1);
			y0 = std::max(y0, cy0); y1 = std::min(y1, cy1);
			for(int yy = y0; yy <= y1; yy++) for(int xx = x0; xx <= x1; xx++) out[(uint32_t)yy * outWidth + (uint32_t)xx] = c;
		};
		for(const SnesHdM7Zone& zn : m7Zones) {
			const int cy0 = (zn.AreaY0 + (int)dstY) * (int)scale;
			const int cy1 = std::min((int)hdHeight - 1, (zn.AreaY1 + 1 + (int)dstY) * (int)scale - 1);
			// limites de la zone (vert)
			fillRect(0, (zn.Y0 + (int)dstY) * (int)scale, (int)outWidth - 1, (zn.Y0 + (int)dstY) * (int)scale + thick - 1, 0xFF00C000, cy0, cy1);
			if(!zn.Perspective || !zn.HasPinhole) continue;
			int hy = (int)std::lround((zn.Horizon + dstY) * scale);
			for(int xx = 0; xx < (int)outWidth; xx += 8 * thick) fillRect(xx, hy, xx + 4 * thick - 1, hy + thick - 1, 0xFFFF00FF, cy0, cy1);
			int ax = (int)std::lround((zn.AxisX + dstX) * scale), ay = (zn.Y1 + (int)dstY) * (int)scale;
			fillRect(ax - 6 * thick, ay - thick, ax + 6 * thick, ay, 0xFFFFFFFF, cy0, cy1);
			fillRect(ax - thick / 2, ay - 12 * thick, ax + thick / 2, ay, 0xFFFFFFFF, cy0, cy1);

			const int step = 64;
			int gx0 = (int)std::floor((zn.Cx - 640.0) / step), gx1 = (int)std::ceil((zn.Cx + 640.0) / step);
			int gy0 = (int)std::floor((zn.Cy - 640.0) / step), gy1 = (int)std::ceil((zn.Cy + 640.0) / step);
			for(int gy = gy0; gy <= gy1; gy++) {
				for(int gx = gx0; gx <= gx1; gx++) {
					double u = gx * step, w = gy * step, sx, syG, syT, ppt, ppt2;
					if(!zn.Project(u, w, 0.0, sx, syG, ppt)) continue;
					if(!zn.Project(u, w, 24.0, sx, syT, ppt2)) continue;
					int px = (int)std::lround((sx + dstX) * scale);
					if(px < -16 || px > (int)outWidth + 16) continue;
					int pyG = (int)std::lround((syG + dstY) * scale), pyT = (int)std::lround((syT + dstY) * scale);
					int r = std::max(thick, (int)std::lround(ppt * scale * 1.5));
					r = std::min(r, 6 * thick);
					fillRect(px - thick / 2, pyT, px + thick / 2, pyG, 0xFFFFE000, cy0, cy1);
					fillRect(px - r, pyG - r, px + r, pyG + r, 0xFFFF2020, cy0, cy1);
					fillRect(px - r / 2 - 1, pyT - r / 2 - 1, px + r / 2 + 1, pyT + r / 2 + 1, 0xFF20E0FF, cy0, cy1);
				}
			}
		}
		// <SpriteLight> : cadre vert = tile reconnue qui porte une lumiere, orange = reconnue mais sans lumiere
		// (hors du sol avec distance=0, plane=0, hors vue...) ; anneau de la couleur de la lumiere au sol + trait jusqu'a sa hauteur
		for(const SlDebugBox& b : slDbgBoxes) {
			const uint32_t c = slLitKeys.count(b.Key) ? 0xFF20FF40 : 0xFFFF9020;
			const int x0 = b.X0 * (int)scale, y0 = b.Y0 * (int)scale, x1 = (b.X1 + 1) * (int)scale - 1, y1 = (b.Y1 + 1) * (int)scale - 1;
			fillRect(x0, y0, x1, y0 + thick - 1, c, 0, (int)hdHeight - 1); fillRect(x0, y1 - thick + 1, x1, y1, c, 0, (int)hdHeight - 1);
			fillRect(x0, y0, x0 + thick - 1, y1, c, 0, (int)hdHeight - 1); fillRect(x1 - thick + 1, y0, x1, y1, c, 0, (int)hdHeight - 1);
		}
		for(const SlDebugLight& L : slDbgLights) {
			const SnesHdM7Zone& zn = m7Zones[m7Views[L.View]];
			const int cy0 = (zn.AreaY0 + (int)dstY) * (int)scale, cy1 = std::min((int)hdHeight - 1, (zn.AreaY1 + 1 + (int)dstY) * (int)scale - 1);
			double sx, syG, syT, ppt, ppt2;
			if(!zn.Project(L.U, L.V, 0.0, sx, syG, ppt) || !zn.Project(L.U, L.V, L.H, sx, syT, ppt2)) continue;
			const int px = (int)std::lround((sx + dstX) * scale), pyG = (int)std::lround((syG + dstY) * scale), pyT = (int)std::lround((syT + dstY) * scale);
			const uint32_t c = 0xFF000000 | L.Color;
			fillRect(px - thick / 2, std::min(pyT, pyG), px + thick / 2, std::max(pyT, pyG), c, cy0, cy1);
			fillRect(px - 3 * thick, pyG - thick, px + 3 * thick, pyG + thick, c, cy0, cy1);
			fillRect(px - 2 * thick, pyT - 2 * thick, px + 2 * thick, pyT + 2 * thick, 0xFFFFFFFF, cy0, cy1);
		}
		uint32_t fn = _framePack->ScreenInfo.FrameNumber;
		if(fn % 120 == 0 && sprLightCand) {
			MessageManager::Log("[HD-SPRITELIGHT] " + std::to_string(slDbgBoxes.size()) + " tile(s) reconnue(s), " + std::to_string(slDbgLights.size()) + " lumiere(s)");
		}
		if(fn % 120 == 0) {
			std::string msg = "[HD-M7CAM] " + std::to_string(m7Zones.size()) + " zone(s) :";
			for(const SnesHdM7Zone& zn : m7Zones) {
				char buf[256];
				snprintf(buf, sizeof(buf), " [lignes %d-%d %s horizon %.1f focale %.1f hauteur %.1f camera (%.1f, %.1f) cap %.0f deg]",
					zn.Y0, zn.Y1, zn.Perspective ? (zn.HasPinhole ? "perspective" : "perspective SANS camera") : "plane",
					zn.Horizon, zn.Focal, zn.Height, zn.Cx, zn.Cy, std::atan2(zn.Fx, -zn.Fy) * 57.29578);
				msg += buf;
			}
			MessageManager::Log(msg);
		}
	}

	// ====================================================================
	// <2DOverlay> type=distortion (chaleur) : deformation horizontale sinusoidale de l'image finale (avant la video)
	// Parallele par lignes : chaque thread traite ses lignes avec son propre tampon.
	{
		const float twoPi = 6.2831853f;
		const float degToRad = 3.14159265f / 180.0f;
		auto lerpArgb = [](uint32_t c0, uint32_t c1, float f) -> uint32_t {
			uint32_t res = 0xFF000000;
			for(int sh = 0; sh <= 16; sh += 8) {
				const float v0 = (float)((c0 >> sh) & 0xFF), v1 = (float)((c1 >> sh) & 0xFF);
				res |= ((uint32_t)std::min(255.0f, v0 + (v1 - v0) * f + 0.5f)) << sh;
			}
			return res;
		};
		for(size_t i = 0; i < hdOverlays.size(); i++) {
			const SnesHdOverlayInfo& ov = *hdOverlays[i];
			if(!ov.IsDistortion || !ov.Active) continue;
			const uint32_t zy0 = (uint32_t)std::clamp(ov.ZoneY0 * (float)hdHeight, 0.0f, (float)hdHeight);
			const uint32_t zy1 = (uint32_t)std::clamp(ov.ZoneY1 * (float)hdHeight, 0.0f, (float)hdHeight);
			const uint32_t zx0 = (uint32_t)std::clamp(ov.ZoneX0 * (float)outWidth, 0.0f, (float)outWidth);
			const uint32_t zx1 = (uint32_t)std::clamp(ov.ZoneX1 * (float)outWidth, 0.0f, (float)outWidth);
			if(zx0 >= zx1 || zy0 >= zy1) continue;
			const float S = (float)scale; // pixels HD par pixel SNES
			const int nT = std::max(1, std::min(_pool.Size(), (int)(zy1 - zy0)));
			_pool.Run(nT, [&](int t) {
				std::vector<uint32_t> rowCopy(outWidth);
				for(uint32_t r = zy0 + (uint32_t)t; r < zy1; r += (uint32_t)nT) {
					const float yS = (float)r / S; // position en lignes SNES
					float dx = ov.DistAmp1 * std::sin(twoPi * (yS / ov.DistWave1 + ov.DistSpeed1 * ov.Time) + ov.DistPhase1 * degToRad)
					         + ov.DistAmp2 * std::sin(twoPi * (yS / ov.DistWave2 + ov.DistSpeed2 * ov.Time) + ov.DistPhase2 * degToRad);
					dx *= S * ov.Alpha; // Alpha = force globale de la distorsion
					uint32_t* row = out + (size_t)r * outWidth;
					const uint8_t* ign = ign2dOn ? &s_ign2D[(size_t)r * outWidth] : nullptr; // <Ignore2DOverlays>
					for(uint32_t x = zx0; x < zx1; x++) rowCopy[x] = row[x];
					for(uint32_t x = zx0; x < zx1; x++) {
						if(ign && ign[x]) continue; // <Ignore2DOverlays> : HUD reste net
						float sx = std::clamp((float)x - dx, (float)zx0, (float)(zx1 - 1));
						const uint32_t ix = (uint32_t)sx;
						const uint32_t ix1 = std::min(ix + 1, zx1 - 1);
						if(ign && (ign[ix] || ign[ix1])) continue; // <Ignore2DOverlays> : une source HUD ne doit pas se recopier en fantome
						row[x] = lerpArgb(rowCopy[ix], rowCopy[ix1], sx - (float)ix);
					}
				}
			});
		}
	}

	// <2DOverlay> type=rays : faisceaux de lumiere additifs (animes), partant d'un point ; HUD (<Ignore2DOverlays>) respecte
	// Intensite calculee sur une grille de noeuds espacee de kRayStep pixels HD, interpolee (bilineaire) pour chaque pixel.
	{
		const float radToDeg = 180.0f / 3.14159265f;
		const int kRayStep = 4;
		for(size_t i = 0; i < hdOverlays.size(); i++) {
			const SnesHdOverlayInfo& ov = *hdOverlays[i];
			if(!ov.IsRays || !ov.Active) continue;
			const uint32_t zy0 = (uint32_t)std::clamp(ov.ZoneY0 * (float)hdHeight, 0.0f, (float)hdHeight);
			const uint32_t zy1 = (uint32_t)std::clamp(ov.ZoneY1 * (float)hdHeight, 0.0f, (float)hdHeight);
			const uint32_t zx0 = (uint32_t)std::clamp(ov.ZoneX0 * (float)outWidth, 0.0f, (float)outWidth);
			const uint32_t zx1 = (uint32_t)std::clamp(ov.ZoneX1 * (float)outWidth, 0.0f, (float)outWidth);
			if(zx0 >= zx1 || zy0 >= zy1) continue;
			const float sx0 = ov.RayX * (float)outWidth;
			const float sy0 = ov.RayY * (float)hdHeight;
			const float diag = std::sqrt((float)outWidth * (float)outWidth + (float)hdHeight * (float)hdHeight);
			const float len = ov.RayLength * diag;
			const int N = ov.RayCount;
			// angle et amplitude de chaque faisceau pour cette image (scintillement + oscillation)
			std::vector<float> bAng(N), bAmp(N);
			for(int k = 0; k < N; k++) {
				const float f = (N > 1) ? (float)k / (float)(N - 1) : 0.5f;
				const float base = (ov.RaySpread >= 360.0f) ? ov.RayAngle + 360.0f * (float)k / (float)N
				                                             : ov.RayAngle + (f - 0.5f) * ov.RaySpread;
				bAng[k] = base + ov.RayWobble * std::sin(6.2831853f * (ov.RaySpeed * 0.5f * ov.Time) + (float)k * 1.7f);
				bAmp[k] = 0.6f + 0.4f * std::sin(6.2831853f * (ov.RaySpeed * ov.Time + (float)k * 0.37f));
			}
			const float invW = 1.0f / std::max(0.01f, ov.RayWidth);
			const float cR = (float)((ov.RayColor >> 16) & 0xFF), cG = (float)((ov.RayColor >> 8) & 0xFF), cB = (float)(ov.RayColor & 0xFF);
			const float gain = ov.Alpha;
			// grille de noeuds : gx x gy, le noeud (i,j) est au pixel HD (zx0 + i*kRayStep, zy0 + j*kRayStep)
			const int gx = (int)((zx1 - zx0) / kRayStep) + 2;
			const int gy = (int)((zy1 - zy0) / kRayStep) + 2;
			std::vector<float> node((size_t)gx * gy, 0.0f);
			const int nN = std::max(1, std::min(_pool.Size(), gy));
			_pool.Run(nN, [&](int tt) {
				for(int j = tt; j < gy; j += nN) {
					const float dy = (float)(zy0 + (uint32_t)(j * kRayStep)) + 0.5f - sy0;
					for(int ii = 0; ii < gx; ii++) {
						const float dx = (float)(zx0 + (uint32_t)(ii * kRayStep)) + 0.5f - sx0;
						const float dist = std::sqrt(dx * dx + dy * dy);
						float I = 0.0f;
						if(dist < len) {
							const float pa = std::atan2(dy, dx) * radToDeg;
							for(int k = 0; k < N; k++) {
								const float d = std::fmod(pa - bAng[k] + 540.0f, 360.0f) - 180.0f; // ecart angulaire dans [-180, 180[
								const float q = d * invW;
								if(q > 3.0f || q < -3.0f) continue;
								I += bAmp[k] * std::exp(-q * q);
							}
							const float fade = 1.0f - dist / len;
							I *= fade * fade * gain;
						}
						node[(size_t)j * gx + ii] = I;
					}
				}
			});
			// ajout additif pixel par pixel (interpolation bilineaire des noeuds)
			const int nT = std::max(1, std::min(_pool.Size(), (int)(zy1 - zy0)));
			_pool.Run(nT, [&](int tt) {
				for(uint32_t r = zy0 + (uint32_t)tt; r < zy1; r += (uint32_t)nT) {
					uint32_t* row = out + (size_t)r * outWidth;
					const uint8_t* ign = ign2dOn ? &s_ign2D[(size_t)r * outWidth] : nullptr;
					const float fy = (float)(r - zy0) / (float)kRayStep;
					const int jy = (int)fy;
					const float ty = fy - (float)jy;
					const float* n0 = &node[(size_t)jy * gx];
					const float* n1 = &node[(size_t)(jy + 1) * gx];
					for(uint32_t x = zx0; x < zx1; x++) {
						if(ign && ign[x]) continue; // <Ignore2DOverlays> : HUD reste net
						const float fx = (float)(x - zx0) / (float)kRayStep;
						const int ix = (int)fx;
						const float tx = fx - (float)ix;
						const float I = (n0[ix] * (1.0f - tx) + n0[ix + 1] * tx) * (1.0f - ty) + (n1[ix] * (1.0f - tx) + n1[ix + 1] * tx) * ty;
						if(I <= 0.0f) continue;
						const uint32_t c = row[x];
						const float rr = (float)((c >> 16) & 0xFF) + cR * I;
						const float gg = (float)((c >> 8) & 0xFF) + cG * I;
						const float bb = (float)(c & 0xFF) + cB * I;
						row[x] = 0xFF000000 | ((uint32_t)std::min(255.0f, rr) << 16) | ((uint32_t)std::min(255.0f, gg) << 8) | (uint32_t)std::min(255.0f, bb);
					}
				}
			});
		}
	}

	// <2DOverlay> type=aurora : rideaux additifs animes (derive, bord inferieur ondule), couleur entre color1 et color2 ; HUD (<Ignore2DOverlays>) respecte
	// Meme principe que les rayons : intensite sur une grille de noeuds (pas de 4 px HD), interpolee bilineairement.
	{
		auto auHash = [](int x, int y, int seed) -> float {
			uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + (uint32_t)seed * 2246822519u;
			h = (h ^ (h >> 13)) * 1274126177u;
			h ^= h >> 16;
			return (float)(h & 0xFFFF) / 65535.0f;
		};
		auto auNoise = [&auHash](float x, float y, int seed) -> float { // bruit de valeur lisse, 0..1 (memes fonctions que les calques)
			const int xi = (int)std::floor(x), yi = (int)std::floor(y);
			const float fx = x - (float)xi, fy = y - (float)yi;
			const float ux = fx * fx * (3.0f - 2.0f * fx), uy = fy * fy * (3.0f - 2.0f * fy);
			const float a = auHash(xi, yi, seed), b = auHash(xi + 1, yi, seed);
			const float c = auHash(xi, yi + 1, seed), d = auHash(xi + 1, yi + 1, seed);
			const float top = a + (b - a) * ux, bot = c + (d - c) * ux;
			return top + (bot - top) * uy;
		};
		const int kAuStep = 4;
		const float S = (float)scale;
		for(size_t i = 0; i < hdOverlays.size(); i++) {
			const SnesHdOverlayInfo& ov = *hdOverlays[i];
			if(!ov.IsAurora || !ov.Active) continue;
			const uint32_t zy0 = (uint32_t)std::clamp(ov.ZoneY0 * (float)hdHeight, 0.0f, (float)hdHeight);
			const uint32_t zy1 = (uint32_t)std::clamp(ov.ZoneY1 * (float)hdHeight, 0.0f, (float)hdHeight);
			const uint32_t zx0 = (uint32_t)std::clamp(ov.ZoneX0 * (float)outWidth, 0.0f, (float)outWidth);
			const uint32_t zx1 = (uint32_t)std::clamp(ov.ZoneX1 * (float)outWidth, 0.0f, (float)outWidth);
			if(zx0 >= zx1 || zy0 >= zy1) continue;
			const float zhS = (float)(zy1 - zy0) / S;                             // hauteur de la zone (pixels SNES)
			const float size = std::max(4.0f, ov.AuroraSize);
			const float drift = ov.AuroraSpeed * ov.Time;                         // derive (pixels SNES)
			const float thr = 1.0f - std::clamp(ov.AuroraCoverage, 0.0f, 1.0f);
			const float fall = std::max(0.05f, ov.AuroraFall);
			const float waveT = (zhS > 0.0f) ? ov.AuroraWave / zhS : 0.0f;        // ondulation en fraction de la zone
			const int seed = ov.FxSeed;
			const int gx = (int)((zx1 - zx0) / kAuStep) + 2;
			const int gy = (int)((zy1 - zy0) / kAuStep) + 2;
			std::vector<float> nI((size_t)gx * gy, 0.0f), nM((size_t)gx * gy, 0.0f);
			const int nN = std::max(1, std::min(_pool.Size(), gy));
			_pool.Run(nN, [&](int tk) {
				for(int j = tk; j < gy; j += nN) {
					const float y = (float)(zy0 + (uint32_t)(j * kAuStep)) + 0.5f;
					const float py = y / S;
					const float t = (y - (float)zy0) / std::max(1.0f, (float)(zy1 - zy0)); // 0 en haut de la zone, 1 en bas
					for(int ii = 0; ii < gx; ii++) {
						const float x = (float)(zx0 + (uint32_t)(ii * kAuStep)) + 0.5f;
						const float u = (x / S - drift) / size;
						const float v = py / (size * 3.0f) + ov.Time * 0.05f;
						const float n = 0.65f * auNoise(u, v, seed) + 0.35f * auNoise(u * 2.03f + 17.0f, v * 2.03f + 9.0f, seed + 1);
						const float edge = auNoise(u * 0.5f + 3.0f, ov.Time * 0.3f, seed + 2) - 0.5f;
						const float tn = t + waveT * edge * 2.0f;
						float prof = std::clamp((tn - (1.0f - fall)) / fall, 0.0f, 1.0f);
						prof = prof * prof * (3.0f - 2.0f * prof);
						float m = std::clamp((n - thr) / 0.12f, 0.0f, 1.0f);
						m = m * m * (3.0f - 2.0f * m);
						nI[(size_t)j * gx + ii] = m * prof * ov.Alpha;
						nM[(size_t)j * gx + ii] = auNoise(u * 0.5f + 5.0f, v * 0.5f + 1.0f, seed + 3);
					}
				}
			});
			const float c1R = (float)((ov.AuroraColor1 >> 16) & 0xFF), c1G = (float)((ov.AuroraColor1 >> 8) & 0xFF), c1B = (float)(ov.AuroraColor1 & 0xFF);
			const float c2R = (float)((ov.AuroraColor2 >> 16) & 0xFF), c2G = (float)((ov.AuroraColor2 >> 8) & 0xFF), c2B = (float)(ov.AuroraColor2 & 0xFF);
			const int nT = std::max(1, std::min(_pool.Size(), (int)(zy1 - zy0)));
			_pool.Run(nT, [&](int tk) {
				for(uint32_t r = zy0 + (uint32_t)tk; r < zy1; r += (uint32_t)nT) {
					uint32_t* row = out + (size_t)r * outWidth;
					const uint8_t* ign = ign2dOn ? &s_ign2D[(size_t)r * outWidth] : nullptr;
					const float fy = (float)(r - zy0) / (float)kAuStep;
					const int jy = (int)fy;
					const float ty = fy - (float)jy;
					const float* i0 = &nI[(size_t)jy * gx];
					const float* i1 = &nI[(size_t)(jy + 1) * gx];
					const float* m0 = &nM[(size_t)jy * gx];
					const float* m1 = &nM[(size_t)(jy + 1) * gx];
					for(uint32_t x = zx0; x < zx1; x++) {
						if(ign && ign[x]) continue; // <Ignore2DOverlays> : HUD reste net
						const float fx = (float)(x - zx0) / (float)kAuStep;
						const int ix = (int)fx;
						const float tx = fx - (float)ix;
						const float I = (i0[ix] * (1.0f - tx) + i0[ix + 1] * tx) * (1.0f - ty) + (i1[ix] * (1.0f - tx) + i1[ix + 1] * tx) * ty;
						if(I <= 0.0f) continue;
						const float M = (m0[ix] * (1.0f - tx) + m0[ix + 1] * tx) * (1.0f - ty) + (m1[ix] * (1.0f - tx) + m1[ix + 1] * tx) * ty;
						const float cR = c1R + (c2R - c1R) * M, cG = c1G + (c2G - c1G) * M, cB = c1B + (c2B - c1B) * M;
						const uint32_t c = row[x];
						const float rr = (float)((c >> 16) & 0xFF) + cR * I;
						const float gg = (float)((c >> 8) & 0xFF) + cG * I;
						const float bb = (float)(c & 0xFF) + cB * I;
						row[x] = 0xFF000000 | ((uint32_t)std::min(255.0f, rr) << 16) | ((uint32_t)std::min(255.0f, gg) << 8) | (uint32_t)std::min(255.0f, bb);
					}
				}
			});
		}
	}

		// <2DSpriteLight> : halo 2D au centre de chaque tile reconnue (sans sol). Additif, ou assombrissant en mode=shadow
		if(!_framePack->Sprite2DLights.empty()) {
			struct Light2D { float cx, cy, rad, cr, cg, cb, inten; bool shadow; };
			std::vector<Light2D> lights2d;
			const float S2 = (float)scale;
			const float tSec = (float)_framePack->ScreenInfo.FrameNumber / 60.0f;
			for(const auto& item : tilesToExpand) {
				if(!item.Tile) continue; // oamIndex=128 = addition HD (pas OAM) : le halo doit aussi les voir
				// contexte des conditions : sens reel de la tile a l'ecran ([hmirror], [!hmirror], [vmirror]...)
				SnesHdPixelData condCtx2d;
				condCtx2d.Tile = item.Tile; condCtx2d.HFlip = item.hFlip; condCtx2d.VFlip = item.vFlip; condCtx2d.IsSprite = true;
				for(auto& rule : _framePack->Sprite2DLights) {
					if(!rule->Matches(item.Tile)) continue;
					bool condOk = true;
					for(auto* c : rule->Conditions) { if(!c->CheckCondition(0, 0, &condCtx2d)) { condOk = false; break; } }
					if(!condOk) continue;
					// centre de la tile, en pixels SNES de la sortie (meme repere que les calques)
					// dx / dy : decalage en pixels SNES, inverse quand la tile est retournee (convention des conditions "nearby")
					const float ox = (float)(item.startX - (int)srcX + (int)dstX) + 0.5f * (float)item.Tile->Width + (item.hFlip ? -rule->OffsetX : rule->OffsetX);
					const float oy = (float)(item.startY - (int)srcY + (int)dstY) + 0.5f * (float)item.Tile->Height + (item.vFlip ? -rule->OffsetY : rule->OffsetY);
					const float fk = rule->Flicker > 0.0f ? 1.0f - rule->Flicker * 0.5f * (1.0f + std::sin(rule->FlickerSpeed * tSec)) : 1.0f;
					lights2d.push_back({ ox * S2, oy * S2, std::max(1.0f, rule->Radius) * S2,
						(float)((rule->Color >> 16) & 0xFF), (float)((rule->Color >> 8) & 0xFF), (float)(rule->Color & 0xFF),
						rule->Intensity * fk, rule->Shadow });
				}
			}
			for(const Light2D& L : lights2d) {
				const int x0 = std::max(0, (int)std::floor(L.cx - L.rad)), x1 = std::min((int)outWidth - 1, (int)std::ceil(L.cx + L.rad));
				const int y0 = std::max(0, (int)std::floor(L.cy - L.rad)), y1 = std::min((int)hdHeight - 1, (int)std::ceil(L.cy + L.rad));
				for(int y = y0; y <= y1; y++) {
					uint32_t* row = out + (size_t)y * outWidth;
					for(int x = x0; x <= x1; x++) {
						const float ddx = (float)x + 0.5f - L.cx, ddy = (float)y + 0.5f - L.cy;
						const float f = std::clamp(1.0f - std::sqrt(ddx * ddx + ddy * ddy) / L.rad, 0.0f, 1.0f);
						const float k = f * f * L.inten;
						if(k <= 0.0f) continue;
						const uint32_t d = row[x];
						float r = (float)((d >> 16) & 0xFF), g = (float)((d >> 8) & 0xFF), b = (float)(d & 0xFF);
						if(L.shadow) { const float keep = std::clamp(1.0f - k, 0.0f, 1.0f); r *= keep; g *= keep; b *= keep; }
						else { r += L.cr * k; g += L.cg * k; b += L.cb * k; }
						row[x] = 0xFF000000u | ((uint32_t)std::clamp(r + 0.5f, 0.0f, 255.0f) << 16) | ((uint32_t)std::clamp(g + 0.5f, 0.0f, 255.0f) << 8) | (uint32_t)std::clamp(b + 0.5f, 0.0f, 255.0f);
					}
				}
			}
		}
		// <2DOverlay> type=plainscreen / ellipse / shadows / clouds / fog : calques poses sur l'image finale (apres la distorsion ; <Ignore2DOverlays> respecte)
	{
		auto fxBlend = [](uint32_t d, uint32_t s, float a) -> uint32_t {
			const float ia = 1.0f - a;
			const float r = ((d >> 16) & 0xFF) * ia + ((s >> 16) & 0xFF) * a;
			const float g = ((d >> 8) & 0xFF) * ia + ((s >> 8) & 0xFF) * a;
			const float b = (d & 0xFF) * ia + (s & 0xFF) * a;
			return 0xFF000000 | ((uint32_t)(r + 0.5f) << 16) | ((uint32_t)(g + 0.5f) << 8) | (uint32_t)(b + 0.5f);
		};
		auto fxHash = [](int x, int y, int seed) -> float {
			uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + (uint32_t)seed * 2246822519u;
			h = (h ^ (h >> 13)) * 1274126177u;
			h ^= h >> 16;
			return (float)(h & 0xFFFF) / 65535.0f;
		};
		auto fxNoise = [&fxHash](float x, float y, int seed) -> float { // bruit de valeur lisse, 0..1
			const int xi = (int)std::floor(x), yi = (int)std::floor(y);
			const float fx = x - (float)xi, fy = y - (float)yi;
			const float ux = fx * fx * (3.0f - 2.0f * fx), uy = fy * fy * (3.0f - 2.0f * fy);
			const float a = fxHash(xi, yi, seed), b = fxHash(xi + 1, yi, seed);
			const float c = fxHash(xi, yi + 1, seed), d = fxHash(xi + 1, yi + 1, seed);
			const float top = a + (b - a) * ux, bot = c + (d - c) * ux;
			return top + (bot - top) * uy;
		};
		const float S = (float)scale;
		const float degToRad = 3.14159265f / 180.0f;
		for(size_t i = 0; i < hdOverlays.size(); i++) {
			const SnesHdOverlayInfo& ov = *hdOverlays[i];
			if(!ov.Active || !(ov.IsPlainScreen || ov.IsEllipse || ov.IsTorch || ov.IsNoise)) continue;
			const uint32_t zy0 = (uint32_t)std::clamp(ov.ZoneY0 * (float)hdHeight, 0.0f, (float)hdHeight);
			const uint32_t zy1 = (uint32_t)std::clamp(ov.ZoneY1 * (float)hdHeight, 0.0f, (float)hdHeight);
			const uint32_t zx0 = (uint32_t)std::clamp(ov.ZoneX0 * (float)outWidth, 0.0f, (float)outWidth);
			const uint32_t zx1 = (uint32_t)std::clamp(ov.ZoneX1 * (float)outWidth, 0.0f, (float)outWidth);
			if(zx0 >= zx1 || zy0 >= zy1) continue;
			const float a = ov.Alpha;
			const uint32_t col = ov.FxColor & 0xFFFFFF;
			const int nT = std::max(1, std::min(_pool.Size(), (int)(zy1 - zy0)));
			if(ov.IsPlainScreen) {
				_pool.Run(nT, [&](int tt) {
					for(uint32_t r = zy0 + (uint32_t)tt; r < zy1; r += (uint32_t)nT) {
						uint32_t* row = out + (size_t)r * outWidth;
						const uint8_t* ign = ign2dOn ? &s_ign2D[(size_t)r * outWidth] : nullptr;
						for(uint32_t x = zx0; x < zx1; x++) {
							if(ign && ign[x]) continue;
							row[x] = fxBlend(row[x], col, a);
						}
					}
				});
			} else if(ov.IsEllipse) {
				const float cx = ov.FxEllipseX * S, cy = ov.FxEllipseY * S;
				const float rx = std::max(0.5f, ov.FxRadiusX * S), ry = std::max(0.5f, ov.FxRadiusY * S);
				const bool neg = ov.FxNegative;
				_pool.Run(nT, [&](int tt) {
					for(uint32_t r = zy0 + (uint32_t)tt; r < zy1; r += (uint32_t)nT) {
						uint32_t* row = out + (size_t)r * outWidth;
						const uint8_t* ign = ign2dOn ? &s_ign2D[(size_t)r * outWidth] : nullptr;
						const float dy = ((float)r + 0.5f - cy) / ry;
						for(uint32_t x = zx0; x < zx1; x++) {
							if(ign && ign[x]) continue;
							const float dx = ((float)x + 0.5f - cx) / rx;
							const bool inside = dx * dx + dy * dy < 1.0f;
							// normal : l'ellipse est teintee ; negatif : tout sauf l'ellipse est couvert (fenetre de jeu)
							if(inside != neg) row[x] = fxBlend(row[x], col, a);
						}
					}
				});
			} else if(ov.IsTorch) {
				// torche : halo doux ; le centre suit le defilement de la couche (position - decalage), copie a la periode 1024
				const float span = 1024.0f * S;
				const float soft = std::clamp(ov.TorchSoft, 0.01f, 1.0f);
				const float rad = std::max(1.0f, ov.TorchRadius * S);
				auto wrapP = [span](float v) { v = std::fmod(v, span); return v < 0.0f ? v + span : v; };
				const float bx = wrapP(ov.TorchX * S - ov.OffsetX * S), by = wrapP(ov.TorchY * S - ov.OffsetY * S);
				const float tcx[2] = { bx, bx - span }, tcy[2] = { by, by - span };
				const float cr = (float)((col >> 16) & 0xFF), cg = (float)((col >> 8) & 0xFF), cb = (float)(col & 0xFF);
				const bool dark = ov.TorchDark;
				const float glow = ov.TorchGlow;
				_pool.Run(nT, [&](int tt) {
					for(uint32_t r = zy0 + (uint32_t)tt; r < zy1; r += (uint32_t)nT) {
						uint32_t* row = out + (size_t)r * outWidth;
						const uint8_t* ign = ign2dOn ? &s_ign2D[(size_t)r * outWidth] : nullptr;
						const float py = (float)r + 0.5f;
						for(uint32_t x = zx0; x < zx1; x++) {
							if(ign && ign[x]) continue;
							const float px = (float)x + 0.5f;
							float L = 0.0f;
							for(int i = 0; i < 2; i++) {
								for(int j = 0; j < 2; j++) {
									const float ddx = px - tcx[i], ddy = py - tcy[j];
									const float rr = std::sqrt(ddx * ddx + ddy * ddy) / rad;
									L = std::max(L, std::clamp((1.0f - rr) / soft, 0.0f, 1.0f));
								}
							}
							const uint32_t d = row[x];
							const float dr = (float)((d >> 16) & 0xFF), dg = (float)((d >> 8) & 0xFF), db = (float)(d & 0xFF);
							float nr, ng, nb;
							if(dark) {
								const float keep = 1.0f - a * (1.0f - L);
								nr = dr * keep + cr * glow * L * a; ng = dg * keep + cg * glow * L * a; nb = db * keep + cb * glow * L * a;
							} else {
								nr = dr + cr * L * a; ng = dg + cg * L * a; nb = db + cb * L * a;
							}
							row[x] = 0xFF000000u | ((uint32_t)std::clamp(nr + 0.5f, 0.0f, 255.0f) << 16) | ((uint32_t)std::clamp(ng + 0.5f, 0.0f, 255.0f) << 8) | (uint32_t)std::clamp(nb + 0.5f, 0.0f, 255.0f);
						}
					}
				});
			} else {
				// ombres / nuages / brouillard : bruit a deux octaves qui derive (direction, vitesse), seuille par la couverture
				const float size = std::max(4.0f, ov.FxSize);
				const float dirRad = ov.FxDirection * degToRad;
				const float ox = std::cos(dirRad) * ov.FxSpeed * ov.Time, oy = std::sin(dirRad) * ov.FxSpeed * ov.Time; // pixels SNES
				const float thr = 1.0f - std::clamp(ov.FxCoverage, 0.0f, 1.0f);
				const int seed = ov.FxSeed, kind = ov.NoiseKind;
				// Bruit calcule une fois par bloc SNES (S x S pixels HD), en parallele ; chaque pixel HD lit la valeur de son bloc.
				auto blockM = [&](int bx, int by) -> float {
					const float px = (float)bx + 0.5f - ox;
					const float py = (float)by + 0.5f - oy;
					const float u = px / size, v = py / size;
					const float n = 0.65f * fxNoise(u, v, seed) + 0.35f * fxNoise(u * 2.03f + 17.0f, v * 2.03f + 9.0f, seed + 1);
					float m;
					if(kind == 2) m = std::clamp((n - (thr - 0.1f)) / 0.4f, 0.0f, 1.0f) * 0.85f; // brouillard : bords doux
					else if(kind == 1) m = std::clamp((n - thr) / 0.08f, 0.0f, 1.0f);            // nuages : bords nets
					else m = std::clamp((n - thr) / 0.12f, 0.0f, 1.0f);                           // ombres
					return m * m * (3.0f - 2.0f * m);
				};
				const int bx0 = (int)(zx0 / S), bx1 = (int)((zx1 - 1) / S);
				const int by0 = (int)(zy0 / S), by1 = (int)((zy1 - 1) / S);
				const int gwz = bx1 - bx0 + 1, ghz = by1 - by0 + 1;
				std::vector<float> nm((size_t)gwz * ghz, 0.0f);
				const int nB = std::max(1, std::min(_pool.Size(), ghz));
				_pool.Run(nB, [&](int tb) {
					for(int j = tb; j < ghz; j += nB) {
						for(int i = 0; i < gwz; i++) {
							nm[(size_t)j * gwz + i] = blockM(bx0 + i, by0 + j);
						}
					}
				});
				_pool.Run(nT, [&](int tt) {
					for(uint32_t r = zy0 + (uint32_t)tt; r < zy1; r += (uint32_t)nT) {
						uint32_t* row = out + (size_t)r * outWidth;
						const uint8_t* ign = ign2dOn ? &s_ign2D[(size_t)r * outWidth] : nullptr;
						const size_t rowOff = (size_t)((int)(r / S) - by0) * gwz;
						for(uint32_t x = zx0; x < zx1; x++) {
							if(ign && ign[x]) continue;
							const float m = nm[rowOff + (size_t)((int)(x / S) - bx0)];
							if(m <= 0.0f) continue;
							row[x] = fxBlend(row[x], col, a * m);
						}
					}
				});
			}
		}
	}

		SnesHdPassTimer tmTail(_tailMs);
	// ÉTAPE 4 : GESTION DES VIDÉOS (pl_mpeg)
	// ====================================================================
	if(_framePack != nullptr && out != nullptr) {
		for(auto& video : _framePack->Videos) {
			if(!video->MatchesCondition()) continue;

			if(!video->IsPlaying && !video->HasPlayed) {
				std::string fullPath = FolderUtilities::CombinePath(_framePack->RootFolder, video->Filename);

				// Lecture depuis la memoire si le fichier a ete precharge par LoadAsync, sinon depuis le disque.
				// (free_when_done = 0 : les donnees restent disponibles pour une relecture)
				if(video->FileData && !video->FileData->empty()) {
					video->VideoPlayer = plm_create_with_memory(video->FileData->data(), video->FileData->size(), 0);
				} else {
					video->VideoPlayer = plm_create_with_filename(fullPath.c_str());
				}
				if(video->VideoPlayer != nullptr) {
					video->VideoWidth = plm_get_width(video->VideoPlayer);
					video->VideoHeight = plm_get_height(video->VideoPlayer);

					if(video->VideoWidth <= 0 || video->VideoHeight <= 0) {
						plm_destroy(video->VideoPlayer);
						video->VideoPlayer = nullptr;
						video->HasPlayed = true;
						continue;
					}

					video->IsPlaying = true;
					video->TimeAccumulator = 0.0;
					plm_set_audio_enabled(video->VideoPlayer, !video->MuteAudio);

					SoundMixer* mixer = _emu->GetSoundMixer();

					plm_set_audio_decode_callback(video->VideoPlayer, [](plm_t* mpeg, plm_samples_t* samples, void* user) {
						SoundMixer* audioMixer = static_cast<SoundMixer*>(user);
						if(audioMixer == nullptr) return;

						int totalValues = samples->count * 2;
						std::vector<int16_t> intSamples(totalValues);

						for(int i = 0; i < totalValues; i++) {
							float f = samples->interleaved[i];
							if(f > 1.0f) f = 1.0f;
							if(f < -1.0f) f = -1.0f;

							intSamples[i] = static_cast<int16_t>(f * 32767.0f);
						}

						uint32_t sampleRate = plm_get_samplerate(mpeg);
						audioMixer->PlayAudioBuffer(intSamples.data(), samples->count, sampleRate);

					}, mixer);

					video->CurrentFramePixels.resize(video->VideoWidth * video->VideoHeight * 4, 0);
				} else {
					video->HasPlayed = true;
					continue;
				}
			}

			// 2. LECTURE & SYNCHRONISATION
			/*if(video->IsPlaying && video->VideoPlayer != nullptr) {
				double fps = plm_get_framerate(video->VideoPlayer);
				if(fps <= 0.0) fps = 30.0;

				double frameTime = 1.0 / fps;
				video->TimeAccumulator += (1.0 / 60.0);

				bool newFrameDecoded = false;
				plm_frame_t* frame = nullptr;

				while(video->TimeAccumulator >= frameTime) {
					frame = plm_decode_video(video->VideoPlayer);
					video->TimeAccumulator -= frameTime;
					newFrameDecoded = true;
				}

				if(newFrameDecoded && frame != nullptr) {
					plm_frame_to_bgra(frame, video->CurrentFramePixels.data(), video->VideoWidth * 4);
				}

				if(plm_has_ended(video->VideoPlayer) && !video->Loop) {
					video->IsPlaying = false;
					video->HasPlayed = true;
					plm_destroy(video->VideoPlayer);
					video->VideoPlayer = nullptr;
					video->CurrentFramePixels.clear();
					continue;
				}



				// 3. DESSIN DES PIXELS SUR L'ÉCRAN 'out'
				if(!video->CurrentFramePixels.empty()) {
					uint32_t* videoPixels = reinterpret_cast<uint32_t*>(video->CurrentFramePixels.data());

					if(hdWidth > 0 && hdHeight > 0) {
						if(video->Stretch) {
							// ========================================================
							// MODE STRETCH : ÉTIREMENT PLEIN ÉCRAN VISIBLE
							// ========================================================
							for(uint32_t screenY = 0; screenY < hdHeight; screenY++) {
								int vy = (screenY * video->VideoHeight) / hdHeight;
								uint32_t* videoRow = &videoPixels[vy * video->VideoWidth];
								uint32_t outRow = screenY * outWidth;

								for(uint32_t screenX = 0; screenX < hdWidth; screenX++) {
									int vx = (screenX * video->VideoWidth) / hdWidth;
									uint32_t pixel = videoRow[vx];

									// Si AlphaEnable est actif, on saute le noir pur (#000000). Sinon on dessine tout.
									if(!video->AlphaEnable || (pixel & 0x00FFFFFF) != 0) {
										uint32_t outIdx = outRow + screenX;
										if(video->ZIndex >= _zBuffer[outIdx]) {
											out[outIdx] = pixel | 0xFF000000;
											_zBuffer[outIdx] = video->ZIndex;
										}
									}
								}
							}
						} else {
							// ========================================================
							// MODE NORMAL : POSITIONNEMENT 1:1 (X, Y)
							// ========================================================
							int startX = video->X;
							int startY = video->Y;
							int maxW = std::min(video->VideoWidth, (int)hdWidth - startX);
							int maxH = std::min(video->VideoHeight, (int)hdHeight - startY);

							if(maxW > 0 && maxH > 0) {
								for(int y = 0; y < maxH; y++) {
									for(int x = 0; x < maxW; x++) {
										int screenX = startX + x;
										int screenY = startY + y;

										if(screenX >= 0 && screenX < (int)hdWidth && screenY >= 0 && screenY < (int)hdHeight) {
											uint32_t pixel = videoPixels[y * video->VideoWidth + x];

											// Si AlphaEnable est actif, on saute le noir pur (#000000). Sinon on dessine tout.
											if(!video->AlphaEnable || (pixel & 0x00FFFFFF) != 0) {
												uint32_t outIdx = screenY * outWidth + screenX;

												if(video->ZIndex >= _zBuffer[outIdx]) {
													out[outIdx] = pixel | 0xFF000000;
													_zBuffer[outIdx] = video->ZIndex;
												}
											}
										}
									}
								}
							}
						}
					}
				}


			}
			*/

			// 2. LECTURE & SYNCHRONISATION
if(video->IsPlaying && video->VideoPlayer != nullptr) {

	double fps = plm_get_framerate(video->VideoPlayer);
	if(fps <= 0.0) fps = 30.0;

	double frameTime = 1.0 / fps;
	video->TimeAccumulator += (1.0 / 60.0);

	bool newFrameDecoded = false;
	plm_frame_t* frame = nullptr;

	while(video->TimeAccumulator >= frameTime) {
		frame = plm_decode_video(video->VideoPlayer);
		video->TimeAccumulator -= frameTime;
		newFrameDecoded = true;
	}

	if(newFrameDecoded && frame != nullptr) {
		plm_frame_to_bgra(frame, video->CurrentFramePixels.data(), video->VideoWidth * 4);
	}

	// === GESTION DE LA FIN ET DE LA BOUCLE ===
	if(plm_has_ended(video->VideoPlayer)) {
		if(video->LoopTargetFrame != 0) {
			// La vidéo boucle
			if(video->LoopTargetFrame > 0) {
				// On cherche le temps (en secondes) correspondant à la frame demandée
				double targetTime = (double)video->LoopTargetFrame / fps;
				plm_seek(video->VideoPlayer, targetTime, false);
			} else {
				// Boucle infinie classique depuis le début
				plm_rewind(video->VideoPlayer);
			}
			// On lit la nouvelle première frame
			frame = plm_decode_video(video->VideoPlayer);
			if(frame != nullptr) {
				plm_frame_to_bgra(frame, video->CurrentFramePixels.data(), video->VideoWidth * 4);
			}
		} else {
			// La vidéo s'arrête
			video->IsPlaying = false;
			video->HasPlayed = true;
			plm_destroy(video->VideoPlayer);
			video->VideoPlayer = nullptr;
			video->CurrentFramePixels.clear();
			continue;
		}
	}

	// 3. DESSIN DES PIXELS SUR L'ÉCRAN 'out' !
	if(!video->CurrentFramePixels.empty()) {
		uint32_t* videoPixels = reinterpret_cast<uint32_t*>(video->CurrentFramePixels.data());

		if(hdWidth > 0 && hdHeight > 0) {
			if(video->Stretch) {
				// ========================================================
				// MODE STRETCH : ÉTIREMENT PLEIN ÉCRAN VISIBLE
				// ========================================================
				for(uint32_t screenY = 0; screenY < hdHeight; screenY++) {
					int vy = (screenY * video->VideoHeight) / hdHeight;
					uint32_t* videoRow = &videoPixels[vy * video->VideoWidth];
					uint32_t outRow = screenY * outWidth;

					for(uint32_t screenX = 0; screenX < hdWidth; screenX++) {
						int vx = (screenX * video->VideoWidth) / hdWidth;
						uint32_t pixel = videoRow[vx];

						// Si AlphaEnable est actif, on saute le noir pur (#000000). Sinon on dessine tout.
						if(!video->AlphaEnable || (pixel & 0x00FFFFFF) != 0) {
							uint32_t outIdx = outRow + screenX;
							if(video->ZIndex >= _zBuffer[outIdx]) {
								out[outIdx] = pixel | 0xFF000000;
								_zBuffer[outIdx] = video->ZIndex;
							}
						}
					}
				}
			} else {
				// ========================================================
				// MODE NORMAL : POSITIONNEMENT 1:1 (X, Y)
				// ========================================================
				int startX = video->X;
				int startY = video->Y;
				int maxW = std::min(video->VideoWidth, (int)hdWidth - startX);
				int maxH = std::min(video->VideoHeight, (int)hdHeight - startY);

				if(maxW > 0 && maxH > 0) {
					for(int y = 0; y < maxH; y++) {
						for(int x = 0; x < maxW; x++) {
							int screenX = startX + x;
							int screenY = startY + y;

							if(screenX >= 0 && screenX < (int)hdWidth && screenY >= 0 && screenY < (int)hdHeight) {
								uint32_t pixel = videoPixels[y * video->VideoWidth + x];

								// Si AlphaEnable est actif, on saute le noir pur (#000000). Sinon on dessine tout.
								if(!video->AlphaEnable || (pixel & 0x00FFFFFF) != 0) {
									uint32_t outIdx = screenY * outWidth + screenX;

									if(video->ZIndex >= _zBuffer[outIdx]) {
										out[outIdx] = pixel | 0xFF000000;
										_zBuffer[outIdx] = video->ZIndex;
									}
								}
							}
						}
					}
				}
			}
		}
	}
}

		}
	}

	// ====================================================================
	// DIORAMA SNES (doc 59) : couches L0..L3 (+ fixe) tirees de l'image composee et du releve PPU par source,
	// scene 3D dessinee par le GPU (Shared/HdGpuCore). Inactif ou en echec : l'image 2D reste intacte.
	// ====================================================================
	if(_framePack->Dio && out != nullptr) {
		if(!_dio) _dio = SnesHdDioCreate();
		SnesHdDioFrame df;
		df.BgCol = dioBgCol; df.BgZ = dioBgZ; df.BgPileMask = dioPileMask; df.TrCol = dioTrCol; df.TrZ = dioTrZ; df.TrG = dioTrG; df.OwnG = dioOwnG; df.OwnSl = dioOwnSl; df.TrSl = dioTrSl;
		df.Out = out; df.Z = _zBuffer.data(); df.OutW = outWidth; df.OutH = hdHeight; df.Scale = scale;
		df.SrcX = (int)srcX; df.SrcY = (int)srcY; df.DstX = (int)dstX; df.DstY = (int)dstY;
		df.SdWidth = _baseFrameInfo.Width; df.Wide = wsExt > 0;
		df.Rec = console->GetPpu()->GetHdDioBuffer();
		df.Backdrop = console->GetPpu()->GetHdDioBackdrop();
		df.Palette = _calculatedPalette;
		const SnesPpuState dioPpu = console->GetPpu()->GetState();
		df.BgMode = dioPpu.BgMode; df.Bg3Priority = dioPpu.Mode1Bg3Priority;
		// une image qui melange Mode 7 et un autre mode (Mario Kart : HUD en Mode 1) compte comme Mode 7 (pas encore pris en charge)
		if(hdBuffer && _baseFrameInfo.Width == 256) {
			for(uint32_t r = 0; r < 239 && df.BgMode != 7; r++) { if(hdBuffer[r * 256 + 128].IsMode7 || hdBuffer[r * 256 + 8].IsMode7) df.BgMode = 7; }
		}
		df.FrameNumber = _framePack->ScreenInfo.FrameNumber; df.Screen = &_framePack->ScreenInfo; df.Pool = &_pool;
		df.SetTex = setTexRule.empty() ? nullptr : setTexRule.data(); df.SetTexN = (uint32_t)setTexRule.size(); // <setTexture> sous les sprites
		const auto tDioRun = std::chrono::steady_clock::now();
		const bool dioDrawn = SnesHdDioRun(*_dio, *_framePack, df);
		SnesHdDioPost(*_dio, *_framePack, df, dioDrawn); // <DayNight> en 2D si la scene n'a pas ete dessinee
		_dioRunMs += msSince(tDioRun);
		if(++_dioFrames >= 300) { // [HD-SNES-DIORAMA] cout par image (detail des phases du diorama : journal du diorama lui-meme)
			char dbuf[200];
			snprintf(dbuf, sizeof(dbuf), "[HD-SNES-DIORAMA] ms/image : captures du filtre %.2f, diorama (couches + scene + GPU) %.2f", _dioCapMs / _dioFrames, _dioRunMs / _dioFrames);
			MessageManager::Log(dbuf);
			_dioCapMs = _dioRunMs = 0.0; _dioFrames = 0;
		}
	}

	// ====================================================================
	// ÉTAPE 5 : MASQUAGE DES BANDES NOIRES (Si Stretch == false)
	// ====================================================================
	if(!stretch && out != nullptr) {
		uint32_t topPx = overscan.Top * scale;
		uint32_t btmPx = (_baseFrameInfo.Height - overscan.Bottom) * scale;
		uint32_t leftPx = overscan.Left * scale;
		uint32_t rightPx = (_baseFrameInfo.Width - overscan.Right) * scale;

		// Bande supérieure
		for(uint32_t y = 0; y < topPx && y < hdHeight; y++) {
			for(uint32_t x = 0; x < outWidth; x++) {
				out[y * outWidth + x] = 0xFF000000;
				_zBuffer[y * outWidth + x] = 255;
			}
		}
		// Bande inférieure
		for(uint32_t y = btmPx; y < hdHeight; y++) {
			for(uint32_t x = 0; x < outWidth; x++) {
				out[y * outWidth + x] = 0xFF000000;
				_zBuffer[y * outWidth + x] = 255;
			}
		}
		// Bandes gauche et droite
		for(uint32_t y = topPx; y < btmPx && y < hdHeight; y++) {
			for(uint32_t x = 0; x < leftPx && x < outWidth; x++) {
				out[y * outWidth + x] = 0xFF000000;
				_zBuffer[y * outWidth + x] = 255;
			}
			for(uint32_t x = rightPx; x < outWidth; x++) {
				out[y * outWidth + x] = 0xFF000000;
				_zBuffer[y * outWidth + x] = 255;
			}
		}
	}

	// ====================================================================
	// ÉTAPE 6 : VERROUILLAGE FINAL DE L'ALPHA
	// ====================================================================
	if(out != nullptr && hdWidth > 0 && hdHeight > 0) {
		for(uint32_t y = 0; y < hdHeight; y++) {
			for(uint32_t x = 0; x < hdWidth; x++) {
				out[y * outWidth + x] |= 0xFF000000;
			}
		}
	}

	// Chronometrage des passes : moyenne sur 300 frames
	if(++_passFrames >= 300) {
		const double total = _passMs[0] + _passMs[1] + _passMs[2] + _passMs[3] + _passMs[4];
		char buf[224];
		snprintf(buf, sizeof(buf), "[HD-PASS] ms/frame : m7 %.2f, compose %.2f, reflets %.2f, eclairage %.2f, atmosphere %.2f (total %.2f)",
			_passMs[0] / _passFrames, _passMs[1] / _passFrames, _passMs[2] / _passFrames,
			_passMs[3] / _passFrames, _passMs[4] / _passFrames, total / _passFrames);
		MessageManager::Log(buf);
		char buf2[200];
		snprintf(buf2, sizeof(buf2), "[HD-PASS] filtre : total %.2f ms/frame, attente de l'emulation %.2f ms/frame",
			_filterMs / _passFrames, _idleMs / _passFrames);
		MessageManager::Log(buf2);
		const double passesAvg = (_passMs[0] + _passMs[1] + _passMs[2] + _passMs[3] + _passMs[4]) / _passFrames;
		const double gs = _gpuSubmitMs / _passFrames, gf = _gpuFetchMs / _passFrames, tl = _tailMs / _passFrames;
		const double pb = _prepBeforeMs / _passFrames - gs;
		const double pa = _prepAfterMs / _passFrames - gf;
		const double reste = _filterMs / _passFrames - passesAvg - gs - gf - tl - pb - pa;
		char buf3[280];
		snprintf(buf3, sizeof(buf3), "[HD-PASS] autres : GPU envoi %.2f, GPU recuperation %.2f, fin %.2f, preparation avant m7 %.2f, tiles/sprites apres m7 %.2f, non mesure %.2f ms/frame",
			gs, gf, tl, pb, pa, reste);
		MessageManager::Log(buf3);
		// Journal [HD-PASS] tiles/sprites : desactive (mettre a true pour le reactiver)
		constexpr bool kLogHdPassTiles = false;
		char buf4[260];
		snprintf(buf4, sizeof(buf4), "[HD-PASS] tiles/sprites : boucle pixels %.2f, additions+sprites %.2f, effets (preparation) %.2f, taches et tri %.2f ms/frame",
			_prepLoopMs / _passFrames, _prepAddMs / _passFrames, _prepEffectsMs / _passFrames - gf, _prepSortMs / _passFrames);
		if(kLogHdPassTiles) MessageManager::Log(buf4);
		{
			// detail de la composition (temps cumule de tous les coeurs, donc plus grand que "compose" qui est le temps reel)
			static const char* kCmpNames[13] = { "fonds", "tiles", "2DOverlay", "particules 3D", "m7relief", "m7billboard", "m7model (CPU)",
				"modeles GPU (copie)", "m7Effect", "liquide", "2DPerspective", "?", "m7tiles floor=off" };
			std::string det = "[HD-PASS] compose (cumul des coeurs, ms/frame) :";
			bool anyDet = false;
			for(int i = 0; i < 13; i++) {
				const int64_t us = s_cmpUs[i].exchange(0);
				if(us <= 0) continue;
				char b[64]; snprintf(b, sizeof(b), " %s %.2f,", kCmpNames[i], (double)us / 1000.0 / _passFrames);
				det += b; anyDet = true;
			}
			if(anyDet) { det.pop_back(); MessageManager::Log(det); }
		}
		_prepLoopMs = 0;
		_prepAddMs = 0;
		_prepSortMs = 0;
		_prepEffectsMs = 0;
		_gpuSubmitMs = 0;
		_gpuFetchMs = 0;
		_tailMs = 0;
		_prepBeforeMs = 0;
		_prepAfterMs = 0;
		_filterMs = 0;
		_idleMs = 0;
		for(double& ms : _passMs) ms = 0;
		_passFrames = 0;
	}
}
//------------------------------------------------------------------------------------------------------------/


void SnesHdVideoFilter::ApplyFilterSpritesOAMScan(uint32_t scale, uint32_t outWidth, uint32_t outHeight, uint32_t* out)
{
	// 1. Sécurité
	if(!_framePack || !_emu) return;

	SnesConsole* console = (SnesConsole*)_emu->GetConsole().get();
	SnesPpu* ppu = console->GetPpu();
	if(!ppu) return;

	// 2. Récupération de la RAM des sprites brutes (OAM)
	uint8_t* oamRam = ppu->GetSpriteRam(); // 544 octets

	// --- LES PARAMÈTRES GLOBAUX DU PPU ---
	// La SNES permet de choisir deux tailles de sprites parmi une liste.
	// Ces valeurs sont dans le registre $2101 (OBSEL), on les simulera par des valeurs standards 
	// (8x8 et 16x16) pour le prototype, à affiner selon ton PPU.
	int smallSpriteSize = 8;
	int largeSpriteSize = 16;
	// -------------------------------------

	// 3. Boucle sur les 128 Sprites matériels
	for(int i = 0; i < 128; i++) {

		// --- LECTURE DU FORMAT OAM (544 Octets) ---
		// Les 512 premiers octets = 4 octets par sprite (X, Y, Char, Attr)
		uint32_t baseAddr = i * 4;

		// Les 32 derniers octets = La "Table Haute" (High Table) qui contient
		// le 9ème bit de X (pour les X négatifs ou > 255) et la taille du sprite.
		uint32_t highTableAddr = 512 + (i / 4);
		uint8_t highBits = (oamRam[highTableAddr] >> ((i % 4) * 2)) & 0x03;

		bool isLarge = (highBits & 0x02) != 0;
		int xBit9 = (highBits & 0x01) << 8;

		// --- EXTRACTION DES VALEURS ---
		int x = oamRam[baseAddr + 0] | xBit9;
		if(x > 255) x -= 512; // Gestion des nombres signés (hors-écran à gauche)

		int y = oamRam[baseAddr + 1];
		if(y == 240) continue; // Y=240 cache le sprite sur SNES
		if(y > 255) y -= 256;

		uint8_t tileIndex = oamRam[baseAddr + 2];
		uint8_t attributes = oamRam[baseAddr + 3];

		bool vFlip = (attributes & 0x80) != 0;
		bool hFlip = (attributes & 0x40) != 0;
		uint8_t priority = (attributes & 0x30) >> 4;
		uint8_t palette = (attributes & 0x0E) >> 1;
		bool nameTable = (attributes & 0x01) != 0; // Utilise la 2ème page de CHR RAM

		int size = isLarge ? largeSpriteSize : smallSpriteSize;

		// ====================================================================
		// LE TEST FATIDIQUE : CE SPRITE A-T-IL UN PNG HD ?
		// ====================================================================
		// On construit la clé de recherche. Le calcul du Hash dépend fortement 
		// de la façon dont 'MemoryHash' est généré dans ton loader pour les sprites.
		// En général, le Hash est (TileIndex | (NameTable << 8)).

		SnesHdTileKey key;
		key.MemoryHash = tileIndex | (nameTable ? 0x100 : 0x00);
		key.PaletteHash = 0; // Souvent 0 pour les sprites selon les packs
		key.Bpp = SnesBpp::Bpp4; // Les sprites sont toujours en 4BPP sur SNES
		key.IsLargeTile = isLarge;
		key.IsSprite = true;

		auto it = _framePack->TileByKey.find(key);
		if(it != _framePack->TileByKey.end() && !it->second.empty()) {

			// ON A TROUVÉ UN SPRITE HD !
			SnesHdPackTileInfo* hdTile = nullptr;

			// On cherche le bon PNG parmi les conditions
			for(auto* tile : it->second) {
				if(tile->MatchesCondition(x, y, nullptr)) {
					hdTile = tile;
					break;
				}
			}

			if(hdTile == nullptr || hdTile->HdTileData.empty()) continue;

			// ====================================================================
			// DESSIN DU SPRITE HD (SANS CLIPPING !)
			// ====================================================================
			// On calcule le Z-Index du sprite à partir de sa priorité matérielle
			uint8_t pixelZ = 20 + (priority * 4);

			uint32_t pngWidth = hdTile->Width * scale;
			uint32_t pngHeight = hdTile->Height * scale;

			// On dessine toute la surface du PNG !
			for(uint32_t py = 0; py < pngHeight; py++) {
				for(uint32_t px = 0; px < pngWidth; px++) {

					// Position finale sur l'écran HD
					int32_t screenX = (x * scale) + px;
					int32_t screenY = (y * scale) + py;

					// Culling : On ne dessine pas en dehors de l'écran final
					if(screenX < 0 || screenX >= (int32_t)outWidth || screenY < 0 || screenY >= (int32_t)outHeight) {
						continue;
					}

					// Lecture du pixel PNG avec gestion du Flip !
					uint32_t readX = hFlip ? (pngWidth - 1 - px) : px;
					uint32_t readY = vFlip ? (pngHeight - 1 - py) : py;

					uint32_t hdColorFromPng = hdTile->HdTileData[readY * pngWidth + readX];
					uint32_t alpha = (hdColorFromPng >> 24) & 0xFF;

					if(alpha > 0) {
						uint32_t pixelIndex = screenY * outWidth + screenX;

						// === LE Z-TEST ===
						// On ne dessine le sprite OAM que s'il est DEVANT ce qui est déjà dessiné.
						if(pixelZ >= _zBuffer[pixelIndex]) {

							// Opacité maximale (ou mixage si tu veux l'Alpha Blending complet ici)
							out[pixelIndex] = hdColorFromPng | 0xFF000000;

							// On met à jour le Z-Buffer
							_zBuffer[pixelIndex] = pixelZ;
						}
					}
				}
			}
		}
	}
}

/*-------------------------------------------------------------------------------------------------------------------*/
	/*
conservation des fonds sous les sprites masqués : Lorsqu'un sprite est marqué blank ou disable, 
FinalColor récupère la couleur déjà présente dans out (ou UnderlyingColor par défaut) au lieu de forcer 0x00000000. 
Cela élimine les trous noirs/fantômes autour des karts ou des personnages.

Réinitialisation de la profondeur (finalZ = 0) : Pour toute tuile masquée sans remplacement HD, le Z-buffer local est remis à zéro pour que les arrière-plans, le Mode 7 et les calques <background> puissent s'afficher librement à cet endroit.

Isolation stricte de hasHdReplacement : Si la tuile a le flag IsDisabled = true, elle est exclue du rendu HD (hasHdReplacement = false), évitant tout conflit d'affichage.
	
	*/

void SnesHdVideoFilter::ApplyFilterSpritesStandard(uint32_t x, uint32_t y, uint32_t scale, uint32_t outWidth,
																	 uint32_t sdColor, const SnesHdPixelData& hdData,
																	 uint8_t pixelZ, uint32_t* out)
{
	// ====================================================================
	// 1. DÉTERMINATION DES RÈGLES D'EFFACEMENT ET DE REMPLACEMENT
	// ====================================================================
	bool isTileDisabled = (hdData.Tile != nullptr && hdData.Tile->IsDisabled);
	bool hasHdReplacement = (hdData.Tile != nullptr && !hdData.Tile->HdTileData.empty() && !isTileDisabled);
	bool eraseThisTile = hasHdReplacement || isTileDisabled;

	// Règles globales d'effacement du pack
	if(!hdData.IsSprite) {
		if(_framePack->DisableOriginalTiles) {
			eraseThisTile = true;
		} else {
			if(hdData.SourceLayer == 0 && _framePack->DisableBg1) eraseThisTile = true;
			else if(hdData.SourceLayer == 1 && _framePack->DisableBg2) eraseThisTile = true;
			else if(hdData.SourceLayer == 2 && _framePack->DisableBg3) eraseThisTile = true;
			else if(hdData.SourceLayer == 3 && _framePack->DisableBg4) eraseThisTile = true;
		}
	} else {
		if(_framePack->DisableOriginalSprites) {
			eraseThisTile = true;
		}
	}

	// ====================================================================
	// 2. BOUCLE DE RENDU PIXEL PAR PIXEL
	// ====================================================================
	for(uint32_t sy = 0; sy < scale; sy++) {
		for(uint32_t sx = 0; sx < scale; sx++) {

			uint32_t pixelIndex = (y * scale + sy) * outWidth + (x * scale + sx);
			uint32_t finalColor = sdColor | 0xFF000000;
			uint8_t finalZ = pixelZ;

			// --- ÉTAPE A : NETTOYAGE DU PIXEL NATIF ---
			if(eraseThisTile) {
				uint32_t currentOutColor = out[pixelIndex];

				if((currentOutColor & 0x00FFFFFF) != 0) {
					// 1. Un décor HD (Mode 7 ou <background>) a déjà été dessiné : on le conserve,
					// COULEUR ET Z-BUFFER. Remettre le Z à 0 ici laissait les passes suivantes
					// (ex : <background> de Z bas) repeindre le décor là où le sprite SD avait des
					// pixels mais où le PNG HD du sprite est transparent ("empreintes" sur le Mode 7).
					continue;
				} else if(hdData.IsSprite) {
					// 2. Pour un sprite : restauration de la couleur du décor cachée sous le sprite
					finalColor = _calculatedPalette[hdData.UnderlyingColor] | 0xFF000000;
				} else if(_framePack->DisableOriginalTiles) {
					// 3. Pour une tuile de décor désactivée : transparent
					finalColor = 0x00000000;
				} else {
					// 4. Restauration standard de l'arrière-plan
					finalColor = _calculatedPalette[hdData.UnderlyingColor] | 0xFF000000;
				}

				finalZ = 0; // Remise à zéro du Z-Buffer pour laisser passer les passes ultérieures
			}

			// --- ÉTAPE B : RENDU DU PNG HD ---
			// Le rendu des tuiles HD est désormais délégué à l'Étape 3 (tilesToExpand)
			// afin de respecter l'ordre des Z-Index et permettre le vrai Alpha Blending
			// avec les <background>. On conserve finalZ = 0 pour ne pas verrouiller le Z-buffer.

			// --- ÉTAPE C : ÉCRITURE PIXEL ET Z-BUFFER ---
			if(finalZ >= _zBuffer[pixelIndex] || finalZ == 0) {
				out[pixelIndex] = finalColor;
				_zBuffer[pixelIndex] = ((finalColor >> 24) == 0) ? 0 : finalZ;
			}
		}
	}
}
//-------------------------------------------------------------------------------------------------------------

bool SnesHdPackTileAtPositionCondition::InternalCheckCondition(int x, int y, SnesHdPixelData* tile)
{
	if(!_screenInfo || !_screenInfo->Ppu) return false;

	SnesPpuState& state = _screenInfo->Ppu->GetStateRef();
	uint16_t* vram = (uint16_t*)_screenInfo->Ppu->GetVideoRam();
	if(!vram) return false;

	std::string logPath = "C:\\Users\\Gwen\\Documents\\Mesen2\\HdPacks\\TileDebug.Log";
	bool shouldLogThisFrame = (_screenInfo->FrameNumber == 60);
	std::ofstream* logfile = nullptr;

	if(shouldLogThisFrame) {
		logfile = new std::ofstream(logPath, std::ios_base::app);
		*logfile << "=== EVALUATION | Condition [" << Name << "] ===" << std::endl;
		*logfile << "Scope : " << (Scope == SnesHdPackConditionScope::Layer ? "LAYER" : "SCREEN") << std::endl;
		*logfile << "Cible Attendue : Tile=$" << HexUtilities::ToHex(this->MemoryHash) << " | Palette=" << this->PaletteHash << std::endl;
	}

	for(int layer = 0; layer < 4; layer++) {
		if((TargetLayers & (1 << layer)) == 0) continue;

		LayerConfig& config = state.Layers[layer];

		// Définition des limites de la boucle selon les Wildcards
		int startX = CheckAnyX ? 0 : this->TileX;
		int endX = CheckAnyX ? (Scope == SnesHdPackConditionScope::Layer ? (config.DoubleWidth ? 63 : 31) : 31) : this->TileX;

		int startY = CheckAnyY ? 0 : this->TileY;
		int endY = CheckAnyY ? (Scope == SnesHdPackConditionScope::Layer ? (config.DoubleHeight ? 63 : 31) : 31) : this->TileY;

		for(int ty = startY; ty <= endY; ty++) {
			for(int tx = startX; tx <= endX; tx++) {

				int tileCol, tileRow;

				// --- 1. CALCUL DES COORDONNÉES SELON LE SCOPE ---
				if(Scope == SnesHdPackConditionScope::Screen) {
					// Mode Écran : On convertit la tuile en pixels (tx * 8), on applique la caméra, et on repasse en tuile (/ 8)
					int mapX = ((tx * 8) + config.HScroll) & 0x3FF;
					int mapY = ((ty * 8) + config.VScroll) & 0x3FF;
					tileCol = mapX / 8;
					tileRow = mapY / 8;
				} else {
					// Mode Layer : On lit directement sur la carte brute (sans la caméra)
					tileCol = tx & (config.DoubleWidth ? 63 : 31);
					tileRow = ty & (config.DoubleHeight ? 63 : 31);
				}

				// --- 2. LOGIQUE VRAM SNES (Gestion des blocs 32x32) ---
				int finalCol = tileCol;
				int finalRow = tileRow;
				int mapOffset = 0;
				if(config.DoubleWidth && finalCol >= 32) { mapOffset += 32 * 32; finalCol -= 32; }
				if(config.DoubleHeight && finalRow >= 32) { mapOffset += (config.DoubleWidth ? 2 : 1) * 32 * 32; finalRow -= 32; }

				int vramIndex = config.TilemapAddress + mapOffset + (finalRow * 32) + finalCol;

				if(vramIndex >= 0x8000) continue; // Sécurité mémoire

				// --- 3. COMPARAISON ---
				uint16_t tileData = vram[vramIndex];
				uint16_t snesTileIndex = tileData & 0x03FF;
				uint32_t snesPalette = (tileData >> 10) & 0x07;

				bool isTileMatch = false;

				// --- LE TRI INTELLIGENT (Index ou Hash ?) ---
				if(this->MemoryHash <= 0xFFFF) {
					// CAS 1 : L'utilisateur a entré un Index VRAM (ex: 101)
					isTileMatch = (this->MemoryHash == snesTileIndex);
				} else {
					// CAS 2 : L'utilisateur a entré un Hash 64-bits (ex: 2FEE8E4AF5240326)

					// 1. On déduit le BPP exact en fonction du Mode BG de la SNES et du Calque
					uint32_t bpp = 2; // Valeur par défaut
					switch(state.BgMode) {
						case 0: bpp = 2; break;
						case 1: bpp = (layer < 2) ? 4 : 2; break;
						case 2: bpp = 4; break;
						case 3: bpp = (layer == 0) ? 8 : 4; break;
						case 4: bpp = (layer == 0) ? 8 : 2; break;
						case 5: bpp = (layer == 0) ? 4 : 2; break;
						case 6: bpp = 4; break;
						case 7: bpp = 8; break;
					}

					// 2. On calcule l'adresse en VRAM (ChrAddress dans Mesen)
					uint32_t tileStart = config.ChrAddress + (snesTileIndex * 4 * bpp);
					size_t wordCount = 4 * bpp;
					uint64_t actualTileHash = 0;

					// 3. On génère la signature 64-bits à la volée !
					for(size_t i = 0; i < wordCount; i++) {
						uint16_t word = vram[(tileStart + i) & 0x7FFF];
						actualTileHash = (actualTileHash * 31) + (word & 0xFF);
						actualTileHash = (actualTileHash * 31) + (word >> 8);
					}


					// MOUCHARD : Si l'émulateur croise la tuile 101, il écrit son vrai hash
					if(logfile && snesTileIndex == 101) {
						*logfile << "=> INFO : Hash reel calcule pour la tuile 101 = $" << HexUtilities::ToHex(actualTileHash) << std::endl;
					}
					isTileMatch = (this->MemoryHash == actualTileHash);
				}

				// --- VÉRIFICATION FINALE ---
				if(isTileMatch) {
					if(this->IgnorePalette || this->PaletteHash == snesPalette) {
						// VICTOIRE !
						if(logfile) {
							*logfile << "======> MATCH PARFAIT SUR LAYER " << (layer + 1)
								<< " | Trouvé à X:" << tx << " Y:" << ty << " <======" << std::endl;
							logfile->close(); delete logfile;
						}
						return true;
					}
				}

			}
		}
	}

	if(logfile) {
		*logfile << "=> ECHEC : Aucune tuile correspondante trouvée." << std::endl;
		logfile->close(); delete logfile;
	}

	return false;
}



//--------------------------------------------------------------------------------------------------
bool SnesHdPackSpriteAtPositionCondition::InternalCheckCondition(int x, int y, SnesHdPixelData* tile)
{
	if(!_screenInfo || !_screenInfo->Ppu) return false;

	uint8_t* oamRam = _screenInfo->Ppu->GetSpriteRam();
	uint16_t* vram = (uint16_t*)_screenInfo->Ppu->GetVideoRam();
	if(!oamRam || !vram) return false;

	SnesPpuState& state = _screenInfo->Ppu->GetStateRef();

	for(int i = 0; i < 128; i++) {
		int offset = i * 4;

		// 1. Lecture des coordonnées avec le VRAI calcul du 9ème bit pour X !
		uint8_t highTableValue = oamRam[0x200 | (i >> 2)] >> ((i << 1) & 0x06);
		static constexpr uint16_t sign[2] = { 0x0000, 0xFF00 };
		int16_t spriteX = (int16_t)(sign[highTableValue & 0x01] | oamRam[offset + 0]);
		uint8_t spriteY = oamRam[offset + 1];

		// Vérification de la visibilité (le comportement par défaut est d'exiger qu'il soit sur l'écran)
		if(!this->ConsiderVisible) {
			if(spriteY >= 240 && spriteY != 255) continue; // Caché en Y par les conventions de la SNES
			if(spriteX <= -64 || spriteX >= 256) continue; // Caché en X (hors écran complètement)
		}

		// On vérifie d'abord si on est à la bonne position.
		// On teste oamRam[offset + 0] ET le vrai spriteX pour assurer une rétrocompatibilité parfaite 
		// si tu avais déjà des lignes configurées avec la valeur tronquée.
		uint8_t oldSpriteX = oamRam[offset + 0];

		/*if((this->CheckAnyX || oldSpriteX == this->TileX || spriteX == this->TileX) &&
			(this->CheckAnyY || spriteY == this->TileY)) {
			*/


		// On vérifie si la position du sprite tombe dans la case 8x8 correspondante (ex: pixels 112 à 119)
		bool matchX = this->CheckAnyX ||
			(spriteX >= this->TileX && spriteX < this->TileX + 8) ||
			(oldSpriteX >= this->TileX && oldSpriteX < this->TileX + 8);

		bool matchY = this->CheckAnyY ||
			(spriteY >= this->TileY && spriteY < this->TileY + 8);

		if(matchX && matchY) {

			// 2. Extraction de l'Index et de la Palette depuis l'OAM de la SNES
			uint16_t snesTileIndex = oamRam[offset + 2] | ((oamRam[offset + 3] & 0x01) << 8);
			uint32_t snesPalette = (oamRam[offset + 3] >> 1) & 0x07;

			bool isTileMatch = false;

			// --- LE TRI INTELLIGENT (Index ou Hash ?) ---
			if(this->MemoryHash <= 0xFFFF) {
				isTileMatch = (this->MemoryHash == snesTileIndex);
			} else {
				uint32_t bpp = 4;
				uint32_t tileAddress = state.OamBaseAddress;
				if(snesTileIndex >= 256) {
					tileAddress += state.OamAddressOffset;
				}

				uint32_t tileStart = tileAddress + ((snesTileIndex % 256) * 4 * bpp);
				size_t wordCount = 4 * bpp;
				uint64_t actualTileHash = 0;

				for(size_t j = 0; j < wordCount; j++) {
					uint16_t word = vram[(tileStart + j) & 0x7FFF];
					actualTileHash = (actualTileHash * 31) + (word & 0xFF);
					actualTileHash = (actualTileHash * 31) + (word >> 8);
				}

				isTileMatch = (this->MemoryHash == actualTileHash);
			}

			// --- VÉRIFICATION FINALE ---
			if(isTileMatch) {
				if(this->IgnorePalette || this->PaletteHash == snesPalette) {
					return true; // Match parfait du sprite !
				}
			}
		}
	}
	return false;
}
//--------------------------------------------------------------------------------------------------
bool SnesHdPackTileNearbyCondition::InternalCheckCondition(int x, int y, SnesHdPixelData* tile)
{
	if(!_screenInfo || !_screenInfo->Ppu) return false;

	SnesPpuState& state = _screenInfo->Ppu->GetStateRef();
	uint16_t* vram = (uint16_t*)_screenInfo->Ppu->GetVideoRam();
	if(!vram) return false;

	// 1. Prise en compte du miroir de la tuile évaluée
	int xSign = (tile && tile->HFlip) ? -1 : 1;
	int ySign = (tile && tile->VFlip) ? -1 : 1;

	int startX = CheckAnyX ? 0 : (x + (OffsetX * xSign));
	int endX = CheckAnyX ? 255 : startX;
	int stepX = CheckAnyX ? 8 : 1;

	int startY = CheckAnyY ? 0 : (y + (OffsetY * ySign));
	int endY = CheckAnyY ? 239 : startY;
	int stepY = CheckAnyY ? 8 : 1;

	for(int layer = 0; layer < 4; layer++) {
		LayerConfig& config = state.Layers[layer];

		// Détermination de la profondeur de couleur (BPP)
		uint32_t bpp = 2;
		switch(state.BgMode) {
			case 0: bpp = 2; break;
			case 1: bpp = (layer < 2) ? 4 : 2; break;
			case 2: bpp = 4; break;
			case 3: bpp = (layer == 0) ? 8 : 4; break;
			case 4: bpp = (layer == 0) ? 8 : 2; break;
			case 5: bpp = (layer == 0) ? 4 : 2; break;
			case 6: bpp = 4; break;
			case 7: bpp = 8; break;
		}

		for(int py = startY; py <= endY; py += stepY) {
			for(int px = startX; px <= endX; px += stepX) {

				uint16_t snesTileIndex = 0;
				uint32_t snesPalette = 0;

				// --- CAS 1 : MODE 7 ---
				if(state.BgMode == 7) {
					if(layer > 0) continue; // Le Mode 7 n'a qu'un seul calque (BG1)

					int mapX = (px + state.Mode7.HScroll) & 0x3FF;
					int mapY = (py + state.Mode7.VScroll) & 0x3FF;

					uint16_t tilemapWord = vram[((mapY / 8) * 128) + (mapX / 8)];
					snesTileIndex = tilemapWord & 0xFF; // Octet de poids faible = Index
					snesPalette = 0;
				}
				// --- CAS 2 : MODES CLASSIQUES (BG0 à BG6) ---
				else {
					int mapX = (px + config.HScroll) & 0x3FF;
					int mapY = (py + config.VScroll) & 0x3FF;

					int tileSizeShift = config.LargeTiles ? 4 : 3; // 16px ou 8px
					int tileCol = mapX >> tileSizeShift;
					int tileRow = mapY >> tileSizeShift;

					int finalCol = tileCol;
					int finalRow = tileRow;
					int mapOffset = 0;

					if(config.DoubleWidth && finalCol >= 32) { mapOffset += 32 * 32; finalCol -= 32; }
					if(config.DoubleHeight && finalRow >= 32) { mapOffset += (config.DoubleWidth ? 2 : 1) * 32 * 32; finalRow -= 32; }

					int vramIndex = config.TilemapAddress + mapOffset + (finalRow * 32) + finalCol;
					if(vramIndex >= 0x8000) continue;

					uint16_t tileData = vram[vramIndex];
					uint16_t baseTileIndex = tileData & 0x03FF;
					snesPalette = (tileData >> 10) & 0x07;

					// Résolution de la sous-tuile 8x8 en mode 16x16
					if(config.LargeTiles) {
						bool hFlip = (tileData & 0x4000) != 0;
						bool vFlip = (tileData & 0x8000) != 0;

						int subX = (mapX / 8) & 1;
						int subY = (mapY / 8) & 1;

						if(hFlip) subX = 1 - subX;
						if(vFlip) subY = 1 - subY;

						snesTileIndex = baseTileIndex + subX + (subY * 16);
					} else {
						snesTileIndex = baseTileIndex;
					}
				}

				// --- VERIFICATION ET HASHING ---
				bool isTileMatch = false;

				if(this->MemoryHash <= 0xFFFF) {
					isTileMatch = (this->MemoryHash == snesTileIndex);
				} else {
					uint32_t tileStart = (state.BgMode == 7)
						? (snesTileIndex * 32) // Mode 7 : 64 octets par tuile = 32 mots VRAM
						: (config.ChrAddress + (snesTileIndex * 4 * bpp));

					size_t wordCount = 4 * bpp;
					uint64_t actualTileHash = 0;

					for(size_t j = 0; j < wordCount; j++) {
						uint16_t word = vram[(tileStart + j) & 0x7FFF];
						actualTileHash = (actualTileHash * 31) + (word & 0xFF);
						actualTileHash = (actualTileHash * 31) + (word >> 8);
					}

					isTileMatch = (this->MemoryHash == actualTileHash);
				}

				if(isTileMatch) {
					if(this->IgnorePalette || this->PaletteHash == snesPalette) {
						return true;
					}
				}
			}
		}
	}

	return false;
}
//--------------------------------------------------------------------------------------------------
/* Vérifie si un sprite matériel est proche d'une position donnée (x, y) sur l'écran SNES.
* @param x La coordonnée X de la position à vérifier.
* @param y La coordonnée Y de la position à vérifier.
* @param tile Pointeur vers les données du sprite HD (peut être null si non utilisé).
*/
bool SnesHdPackSpriteNearbyCondition::InternalCheckCondition(int x, int y, SnesHdPixelData* tile)
{
	if(!_screenInfo || !_screenInfo->Ppu) return false;

	uint8_t* oamRam = _screenInfo->Ppu->GetSpriteRam();
	uint16_t* vram = (uint16_t*)_screenInfo->Ppu->GetVideoRam();
	if(!oamRam || !vram) return false;

	static constexpr uint8_t oamWidth[16]  = { 8, 8, 8, 16, 16, 32, 16, 16, 16, 32, 64, 32, 64, 64, 32, 32 };
	static constexpr uint8_t oamHeight[16] = { 8, 8, 8, 16, 16, 32, 32, 32, 16, 32, 64, 32, 64, 64, 64, 32 };
	static constexpr uint16_t sign[2] = { 0x0000, 0xFF00 };

	SnesPpuState& state = _screenInfo->Ppu->GetStateRef();

	// Flip de la tile porteuse de la condition (convention Mesen NES, comme TileNearby) :
	// les decalages s'inversent quand la tile evaluee est retournee.
	// 1) Cas normal : le PPU transmet l'orientation reelle via 'tile' (GetHdTile).
	// 2) Repli (appel sans contexte, ex. additions) : on cherche dans l'OAM le premier
	//    sprite qui recouvre (x, y) - moins fiable si des sprites se chevauchent.
	bool evaluatingHFlip = false;
	bool evaluatingVFlip = false;
	if(tile != nullptr) {
		evaluatingHFlip = tile->HFlip;
		evaluatingVFlip = tile->VFlip;
	} else for(uint8_t si = 0; si < 128; si++) {
		int soff = si * 4;
		uint8_t htv = oamRam[0x200 | (si >> 2)] >> ((si << 1) & 0x06);
		int16_t sx = (int16_t)(sign[htv & 0x01] | oamRam[soff]);
		uint8_t sy_raw = oamRam[soff + 1];
		if(sy_raw >= 240 && sy_raw != 255) continue;
		uint8_t smd = state.OamMode | ((htv & 0x02) << 2); // << 2 (et non << 4) : index 0-15 dans oamWidth/oamHeight
		int sw = oamWidth[smd];
		int sh = oamHeight[smd];
		if(x >= (int)sx && x < (int)(sx + sw) && y >= (int)sy_raw && y < (int)(sy_raw + sh)) {
			uint8_t fl = oamRam[soff + 3];
			evaluatingHFlip = (fl & 0x40) != 0;
			evaluatingVFlip = (fl & 0x80) != 0;
			break;
		}
	}

	int xSign = evaluatingHFlip ? -1 : 1;
	int ySign = evaluatingVFlip ? -1 : 1;
	int targetX = CheckAnyX ? -1 : (x + OffsetX * xSign);
	int targetY = CheckAnyY ? -1 : (y + OffsetY * ySign);

	// --- LOG DE DÉBOGAGE SUR FICHIER HARDCODÉ ---
	/*
	bool isFrame700 = (_screenInfo->FrameNumber == 700);
	std::ofstream debugLog;
	if(isFrame700) {
		debugLog.open("D:\\Documents\\Mesen2\\HdPacks\\Super Mario Kart (USA)\\sprite_nearby_debug.log", std::ios::app);
		debugLog << "=== Frame 700 | Condition [" << Name << "] ===" << std::endl;
		debugLog << "  Roue en (" << x << ", " << y << ") -> Cible en (" << targetX << ", " << targetY << ")" << std::endl;
		debugLog << "  Hash cherché : $" << HexUtilities::ToHex(MemoryHash) << std::endl;
	}
	*/
	
	bool foundHit = false;

	// --- BOUCLE SUR LES 128 SPRITES OAM ---
	for(uint8_t i = 0; i < 128; i++) {
		int offset = i * 4;

		uint8_t highTableValue = oamRam[0x200 | (i >> 2)] >> ((i << 1) & 0x06);
		int16_t spriteX = (int16_t)(sign[highTableValue & 0x01] | oamRam[offset + 0]);
		uint8_t spriteY = oamRam[offset + 1];

		if(spriteY >= 240 && spriteY != 255) continue;

		uint8_t mode = state.OamMode | ((highTableValue & 0x02) << 2);
		int sprWidth = oamWidth[mode];
		int sprHeight = oamHeight[mode];

		// 1. Hitbox du sprite global
		bool matchX = CheckAnyX || (targetX >= spriteX && targetX < (spriteX + sprWidth));
		bool matchY = CheckAnyY || (targetY >= spriteY && targetY < (spriteY + sprHeight));

		// 2. Si le point cible tombe dans la hitbox du sprite, on continue l'analyse
		if(matchX && matchY) {
			foundHit = true;

			uint16_t baseTileIndex = oamRam[offset + 2] | ((oamRam[offset + 3] & 0x01) << 8);

			uint8_t flags = oamRam[offset + 3];
			uint32_t snesPalette = (flags >> 1) & 0x07;

			bool hFlip = (flags & 0x40) != 0;
			bool vFlip = (flags & 0x80) != 0;

			// 2. Calcul du décalage de sous-tuile dans le sprite
			int relX = CheckAnyX ? 0 : (targetX - spriteX);
			int relY = CheckAnyY ? 0 : (targetY - spriteY);

			int subX = relX / 8;
			int subY = relY / 8;

			if(hFlip) subX = (sprWidth / 8 - 1) - subX;
			if(vFlip) subY = (sprHeight / 8 - 1) - subY;

			// 3. Calcul de l'index réel dans la grille VRAM 16x16 de la SNES
			uint16_t col = ((baseTileIndex & 0x0F) + subX) & 0x0F;
			uint16_t row = (((baseTileIndex & 0x1F0) >> 4) + subY) & 0x1F;
			uint16_t subTileIndex = (row << 4) | col;

			bool isTileMatch = false;
			uint64_t actualTileHash = 0;
			// MOUCHARD : Si l'émulateur croise la tuile 101, il écrit son vrai hash
			if(this->MemoryHash <= 0xFFFF) {
				isTileMatch = (this->MemoryHash == subTileIndex);
			} else {
				// 4. Calcul du Hash 64-bits de la sous-tuile 8x8 (32 octets en 4 BPP)
				uint32_t bpp = 4;
				uint32_t tileAddress = state.OamBaseAddress;
				if(subTileIndex >= 256) {
					tileAddress += state.OamAddressOffset;
				}
				// Calcul de l'adresse de départ de la sous-tuile dans la VRAM
				uint32_t tileStart = tileAddress + ((subTileIndex % 256) * 4 * bpp);

				uint8_t tileBuffer[32];
				for(size_t j = 0; j < 16; j++) {
					uint16_t word = vram[(tileStart + j) & 0x7FFF];
					tileBuffer[j * 2] = word & 0xFF;
					tileBuffer[j * 2 + 1] = word >> 8;
				}

				for(size_t j = 0; j < 32; j++) {
					actualTileHash = (actualTileHash * 31) + tileBuffer[j];
				}

				isTileMatch = (this->MemoryHash == actualTileHash);
			}

			// 5. Vérification finale du match avec la palette
			//if(isTileMatch && (this->IgnorePalette || this->PaletteHash == snesPalette )) {
			
			
			if(isTileMatch && (  this->IgnorePalette 
									|| this->PaletteHash == snesPalette 
									|| this->PaletteHash == (snesPalette + 8))) // Normalisation : si la palette renseignée est entre 8 et 15, on la ramène entre 0 et 7
			{
				return true ;
			}
			
		}
	}

	/* if(isFrame700) {		if(!foundHit) {	debugLog << "  => ÉCHEC : Aucun sprite sous le point cible." << std::endl;		}	debugLog.close();	}	*/
	return false;
}
//--------------------------------------------------------------------------------------------------
OverscanDimensions SnesHdVideoFilter::GetOverscan()
{
	auto pack = SnesHdSnapshotActivePack();
	// Si un pack HD est actif et qu'il possède le tag <overscan>
	if(pack != nullptr && pack->HasOverscanConfig) {
		return pack->Overscan;
	} else {
		// Sinon, on appelle gentiment l'overscan standard de la console parent
		return SnesDefaultVideoFilter::GetOverscan();
	}
}
//--------------------------------------------------------------------------------------------------