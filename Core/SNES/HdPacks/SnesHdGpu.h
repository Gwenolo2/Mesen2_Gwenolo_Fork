#pragma once
// =====================================================================================
// MOTEUR 3D GPU des packs HD (OpenGL 3.3 core, contexte invisible ouvert par SDL2).
// Voir docs/claude/11_GPU_3D.md
//
// Le filtre HD compose toujours l'image sur le processeur ; la carte graphique dessine les
// modeles <m7model> dans une image cachee (anticrenelage 4x), avec la MEME projection que le
// code processeur : la table ligne par ligne de la camera Mode 7 est envoyee comme texture et
// le shader de sommets refait la recherche par dichotomie. L'image (couleur premultipliee) et
// la "ligne du sol" de chaque pixel sont relues puis fusionnees par composeBand.
// Indisponible (pas de SDL2.dll, pas d'OpenGL 3.3...) -> le moteur processeur prend le relais.
// =====================================================================================
#include <vector>
#include <string>
#include <unordered_map>
#include <mutex>
#include <thread>
#include <chrono>
#include "SNES/HdPacks/SnesHdMode7Camera.h"

struct SnesHdModelMesh;
struct SnesHdPackBitmapInfo;

struct SnesHdGpuInstance
{
	const SnesHdModelMesh* Mesh = nullptr;
	// placement : (u, v, hauteur) = Model x (x, y, z, 1) ; 3 lignes de 4, u et v RELATIFS a la camera de la vue
	float Model[12] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
	const std::vector<float>* Palette = nullptr; // os animes (12 flottants par emplacement) ; nullptr = statique
	float Ambient = 0.45f, Fade = 1;
	float FarDist = 0;    // <m7world> distance= : au-dela (texels depuis la camera) rien n'est dessine ; 0 = ligne la plus lointaine du jeu
	bool Pinhole = false; // <m7world> : projection par la camera ajustee (droites droites) au lieu de la table par ligne du jeu
	bool Lit3D = false;   // <m7world> : eclaire par pixel (soleil, <m7light>, ombres) ; pixels marques dans la ligne du sol (+100000)
	bool CastShadow = false; // dessine dans la carte d'ombre du soleil (monde, <m7model> immobile) ; sinon ombre douce (BlobR > 0)
	float BlobU = 0, BlobV = 0, BlobR = 0; // ombre douce au pied (relatif a la camera, texels) ; 0 = aucune
};

// <m7world> : eclairage de la vue (repere de la carte u, v, hauteur ; positions relatives a la camera de la vue Cx, Cy)
struct SnesHdGpuLight { float U = 0, V = 0, H = 0, R2 = 1, Cr = 0, Cg = 0, Cb = 0; bool Add = false; };
struct SnesHdGpuWorldLight
{
	bool On = false;
	float Amb = 0.6f;                        // part ambiante du modele
	float Sun[3] = { 0, 0, 1 };              // direction VERS le soleil (u, v, haut), unitaire
	float SunCol[3] = { 0.4f, 0.4f, 0.4f };  // couleur x force (deja ponderee par 1 - Amb)
	bool Shadow = false; float ShadowOp = 0.6f, ShadowHalf = 768.0f; // ombres du soleil (carte d'ombre centree sur la camera)
	std::vector<SnesHdGpuLight> Lights;      // <m7light> / <SpriteLight> (16 au plus)
	std::vector<float> Blobs;                // ombres des sprites : u, v, rayon (texels) ; 32 au plus
	float BlobOp = 0.45f;
	float Cam[3] = { 0, 0, 40 };             // position de la camera (relative), pour orienter les faces
};

// <m7skybox> : ciel dessine dans les lignes de la vue au-dessus du sol Mode 7, derriere les modeles, avec la camera de la vue
struct SnesHdGpuSky
{
	int Mode = 0;                      // 0 aucun, 1 degrade, 2 image (360 degres, de l'horizon a 45 degres), 3 panorama, 4 cube
	float Top[3] = { 0, 0, 0 }, Bottom[3] = { 0, 0, 0 };
	const void* Key = nullptr;         // cle de la texture (envoyee une fois)
	const uint32_t* Pix = nullptr; uint32_t W = 0, H = 0;   // image / panorama (0xAARRGGBB)
	const uint32_t* Face[6] = { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr }; uint32_t FaceSize = 0; // cube : gauche, devant, droite, derriere, haut, bas
	float YawDeg = 0, PitchDeg = 0;    // rotation du ciel (cumul de la vitesse) et decalage vertical (offset=)
};

struct SnesHdGpuView
{
	const SnesHdM7Zone* Zone = nullptr;
	int ClipY0 = 0, ClipY1 = 0;    // lignes HD de la vue (incluses)
	int SkyY0 = -1, SkyY1 = -1;    // <m7skybox> : lignes HD du ciel (au-dessus du sol Mode 7), -1 = pas de ciel
	SnesHdGpuWorldLight Lit;       // <m7world> : lumieres et ombres
	std::vector<SnesHdGpuInstance> Instances;
};

class SnesHdGpu
{
public:
	static SnesHdGpu& Get();
	// Diorama SNES (doc 59) : relache le contexte avant que HdGpuCore (diorama) active le sien sur le meme thread
	void ReleaseForOtherContext() { ReleaseCurrent(); }

	// Ouvre le contexte au premier appel (une seule tentative). Faux = moteur processeur.
	bool Available();
	const std::string& Info() const { return _info; }

	// Dessine les modeles de toutes les vues dans une image w x h (pixels HD), mais seulement dans le
	// rectangle [rx0..rx1] x [ry0..ry1] (inclus) ou ils se trouvent : effacement, dessin et relecture limites.
	// outColor / outGround : rectangle seulement (largeur rx1-rx0+1), lignes de haut en bas.
	// outColor : ARGB premultiplie (0 = rien) ; outGround : ligne du sol (pixels SNES), -1 = rien.
	// En deux temps pour ne pas attendre la carte graphique :
	//  SubmitModels : dessin + relecture lancee en arriere-plan (PBO), retour immediat ;
	//  FetchModels  : recuperation (normalement deja prete) au moment de la fusion, meme frame.
	bool SubmitModels(const std::vector<SnesHdGpuView>& views, uint32_t w, uint32_t h, float scale, float dstX, float dstY,
		int rx0, int ry0, int rx1, int ry1, const SnesHdGpuSky* sky = nullptr);
	bool FetchModels(std::vector<uint32_t>& outColor, std::vector<float>& outGround);
	// Comme FetchModels, sans copie : les deux tampons PBO restent projetes en memoire jusqu'a UnmapModels (a appeler sur le
	// thread video apres la fusion). Lignes de BAS EN HAUT (ordre OpenGL) : ligne y du rectangle = color + (rh - 1 - y) * rw.
	bool MapModels(const uint32_t*& color, const float*& ground, int& rw, int& rh);
	void UnmapModels();

private:
	SnesHdGpu() = default;
	bool Init();
	bool MakeCurrent();
	void ReleaseCurrent();
	bool EnsureTargets(uint32_t w, uint32_t h);
	bool BuildPrograms();
	unsigned int GetTexture(SnesHdPackBitmapInfo* bmp);
	struct GpuMesh { unsigned int Vao = 0, Vbo = 0; struct Range { int Mat, First, Count; }; std::vector<Range> Ranges; };
	GpuMesh* GetMesh(const SnesHdModelMesh* mesh);

	std::mutex _lock;
	bool _tried = false, _ok = false;
	std::string _info;
	void* _window = nullptr;
	void* _context = nullptr;
	std::thread::id _currentThread; // thread ou le contexte est actif (evite un changement de contexte par frame)

	unsigned int _progColor = 0, _progGround = 0;
	unsigned int _progSky = 0, _skyVao = 0; // <m7skybox>
	unsigned int _progShadow = 0, _shFbo[2] = { 0, 0 }, _shTex[2] = { 0, 0 }; // <m7world> : carte d'ombre du soleil (indice 0 seul utilise)
	bool EnsureShadow(int vi);
	// carte d'ombre gardee d'une image a l'autre (le monde ne bouge pas) : refaite si le soleil, les modeles ou leur place changent,
	// ou si la camera s'eloigne de plus de 512 texels de son centre (carte en streaming)
	bool _shValid = false; uint64_t _shKey = 0; double _shCx = 0, _shCy = 0;
	float _shE1[3] = {}, _shE2[3] = {}, _shS[3] = {};
	uint32_t _shRenders = 0;
	std::unordered_map<const void*, unsigned int> _skyTex, _skyCube;
	unsigned int _msFbo = 0, _msColor = 0, _msDepth = 0;   // anticrenelage
	unsigned int _rsFbo = 0, _rsColor = 0;                 // couleur resolue
	unsigned int _grFbo = 0, _grTex = 0, _grDepth = 0;     // ligne du sol (1 echantillon)
	unsigned int _tableTex = 0;
	unsigned int _boneTex = 0;
	int _samples = 0;
	uint32_t _w = 0, _h = 0;
	std::unordered_map<const SnesHdModelMesh*, GpuMesh> _meshes;
	std::unordered_map<SnesHdPackBitmapInfo*, unsigned int> _textures;
	std::vector<uint32_t> _tmpColor;
	std::vector<float> _tmpGround;
	double _timeAcc = 0; uint32_t _timeFrames = 0; uint64_t _pixAcc = 0; // mesure du cout
	unsigned int _pboColor = 0, _pboGround = 0;
	size_t _pboCapacity = 0;
	bool _pending = false;
	bool _mapped = false; std::chrono::high_resolution_clock::time_point _mapT0; // MapModels : tampons projetes, debut de la mesure
	int _pendW = 0, _pendH = 0;
};
