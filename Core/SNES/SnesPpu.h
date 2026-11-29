#pragma once
#include "pch.h"
#include "SNES/SnesPpuTypes.h"
#include "Utilities/ISerializable.h"
#include "Utilities/Timer.h"
#include "SNES/HdPacks/SnesHdData.h"


class Emulator;
class SnesConsole;
class InternalRegisters;
class SnesMemoryManager;
class Spc;
class EmuSettings;

class SnesPpu : public ISerializable
{
public:
	constexpr static uint32_t SpriteRamSize = 544;
	constexpr static uint32_t CgRamSize = 512;
	constexpr static uint32_t VideoRamSize = 0x10000;

private:
	constexpr static int SpriteLayerIndex = 4;
	constexpr static int ColorWindowIndex = 5;

	bool _mode7UsedThisFrame = false;

	SnesHdPackData* _hdPack = nullptr;

	Emulator* _emu;
	SnesConsole* _console;
	InternalRegisters* _regs;
	SnesMemoryManager* _memoryManager;
	Spc* _spc;
	EmuSettings* _settings;

	//Temporary data used for the tilemap/tile fetching
	LayerData _layerData[4] = {};
	uint16_t _hOffset = 0;
	uint16_t _vOffset = 0;
	uint16_t _fetchBgStart = 0;
	uint16_t _fetchBgEnd = 0;

	//Temporary data used by the sprite evaluation/fetching
	SpriteInfo _currentSprite = {};
	uint8_t _oamEvaluationIndex = 0;
	uint8_t _oamTimeIndex = 0;
	uint16_t _fetchSpriteStart = 0;
	uint16_t _fetchSpriteEnd = 0;
	uint16_t _spriteEvalStart = 0;
	uint16_t _spriteEvalEnd = 0;
	bool _spriteFetchingDone = false;
	uint8_t _spriteIndexes[32] = {};
	uint8_t _spriteCount = 0;
	uint8_t _spriteTileCount = 0;
	bool _hasSpritePriority[4] = {};
	uint8_t _currentSpritePriorities[4] = { 2, 4, 6, 7 };

	uint16_t _scanline = 0;
	uint32_t _frameCount = 0;

	uint16_t _vblankStartScanline;
	uint16_t _vblankEndScanline;
	uint16_t _baseVblankEndScanline;
	uint16_t _adjustedVblankEndScanline;
	uint16_t _nmiScanline;
	bool _overclockEnabled;
	bool _inOverclockedScanline = false;

	uint8_t _oddFrame = 0;

	SnesPpuState _state;

	uint16_t _drawStartX = 0;
	uint16_t _drawEndX = 0;
	
	uint16_t *_vram = nullptr;
	uint16_t _cgram[SnesPpu::CgRamSize >> 1] = {};
	uint8_t _oamRam[SnesPpu::SpriteRamSize] = {};

	uint16_t *_outputBuffers[2] = {};
	uint16_t *_currentBuffer = nullptr;
	bool _useHighResOutput = false;
	bool _interlacedFrame = false;
	bool _overscanFrame = false;

	uint8_t _mainScreenFlags[256] = {};
	uint16_t _mainScreenBuffer[256] = {};


	// --- HD PACK DATA ---
	SnesHdPixelData _hdMainScreenBuffer[256] = {};
	SnesHdPixelData _hdSubScreenBuffer[256] = {};
	SnesHdPixelData* _hdOutputBuffers[2] = {};
	SnesHdPixelData* _currentHdBuffer = nullptr;

	SnesHdPixelData* _hdSubOutputBuffers[2] = {};
	SnesHdPixelData* _currentHdSubBuffer = nullptr;

	SnesHdPixelData* _hdBehindOutputBuffers[2] = {};
	SnesHdPixelData* _currentHdBehindBuffer = nullptr;

	// Buffers HD de la DERNIERE frame envoyee au decodeur video (figes dans SendFrame).
	// Le filtre HD (thread video) doit lire ceux-ci et non les _current* que le PPU
	// est peut-etre deja en train de remplir pour la frame suivante.
	SnesHdPixelData* _readyHdBuffer = nullptr;
	SnesHdPixelData* _readyHdSubBuffer = nullptr;
	SnesHdPixelData* _readyHdBehindBuffer = nullptr;
	uint8_t _readySpritePriorities[4] = { 2, 4, 7, 10 };

	// HD PACK : masque de la color window de la frame en cours (1 = pixel dans la fenetre),
	// rempli dans ApplyColorMath, decoupe en zones dans SendFrame.
	uint8_t _colorWindowMask[256 * 240] = {};
	uint16_t _cwRowFixedColor[240] = {};
	uint8_t _cwRowOp[240] = {};
	// Capture Mode 7 par ligne (origine + pas), double-bufferisee comme les buffers HD
	SnesHdM7LineCapture _m7Capture[2][240] = {};
	uint8_t _m7CapCur = 0;
	uint8_t _m7CapReady = 1;
	// HD PACK : hash de la tile de chaque case de la carte Mode 7 (128 x 128), releve une fois par frame (premiere ligne Mode 7) :
	// le filtre connait ainsi toutes les cases, meme celles qu'aucun pixel SNES ne montre (pieces au loin, <m7relief>)
	uint32_t _m7Cells[2][128 * 128] = {};
	uint8_t _m7CellsOk[2] = { 0, 0 };
	// Couleur de l'ecran principal AVANT color math, pour les pixels de la fenetre (double-bufferise :
	// le filtre HD lit la frame figee pendant que le PPU remplit la suivante)
	uint16_t _cwPreMathBuffers[2][256 * 240] = {};
	uint16_t* _currentCwPreMath = _cwPreMathBuffers[0];
	uint16_t* _readyCwPreMath = _cwPreMathBuffers[0];
	std::string _lastColorWindowSignature;
	uint32_t _lastColorWindowLogFrame = 0;
	void UpdateColorWindowRegions();

	bool _isHdPackActive = false;


	uint8_t _subScreenPriority[256] = {};
	uint16_t _subScreenBuffer[256] = {};

	uint32_t _mosaicColor[4] = {};
	uint32_t _mosaicPriority[4] = {};
	uint16_t _mosaicScanlineCounter = 0;
	
	uint8_t _oamWriteBuffer = 0;

	bool _timeOver = false;
	bool _rangeOver = false;

	uint8_t _hvScrollLatchValue = 0;
	uint8_t _hScrollLatchValue = 0;

	uint16_t _horizontalLocation = 0;
	bool _horizontalLocToggle = false;
	uint16_t _verticalLocation = 0;
	bool _verticalLocationToggle = false;
	bool _locationLatched = false;
	bool _latchRequest = false;
	uint16_t _latchRequestX = 0;
	uint16_t _latchRequestY = 0;

	Timer _frameSkipTimer;
	bool _skipRender = false;
	uint8_t _configVisibleLayers = 0xFF;

	uint8_t _spritePriority[256] = {};
	uint8_t _spritePalette[256] = {};
	uint8_t _spriteColors[256] = {};
	uint8_t _spritePriorityCopy[256] = {};
	uint8_t _spritePaletteCopy[256] = {};
	uint8_t _spriteColorsCopy[256] = {};

	bool _additionTriggered[128] = {};

	SnesHdPixelData _hdSpriteBuffer[256] = {};
	SnesHdPixelData _hdSpriteBufferCopy[256] = {};
	// Diorama SNES (Sprite2Obj) : hash memoire de la tile de sprite de chaque pixel (meme sans <tile> dans le pack)
	uint64_t _hdSprHash[256] = {};
	uint64_t _hdSprHashCopy[256] = {};
	// Buffer secondaire pour les sprites "derrière" (perdants lors d'un chevauchement)
	SnesHdPixelData _hdSpriteBufferBehind[256] = {};
	SnesHdPixelData _hdSpriteBufferCopyBehind[256] = {};

	// Diorama SNES (doc 59) : releve de chaque source (BG1..BG4, sprites) par ligne, avant le test de priorite.
	// Tampons de frame alloues a la premiere ligne relevee (seulement si le pack a un <Diorama>).
	SnesHdDioPixel _hdDioLine[SnesHdDioSources][256] = {};
	SnesHdDioPixel* _hdDioBuffers[2] = {};
	SnesHdDioPixel* _hdDioReadyBuf = nullptr;
	uint16_t _hdDioBackdrop[2][240] = {};
	uint8_t _hdDioCur = 0;
	uint8_t _hdDioReady = 0;
	bool _hdDioRec = false; // releve actif pour le segment de ligne en cours

	uint32_t _beyondPriorityBuffer[512] = {};
	bool _hasBeyondPriorityPixels = false;

	int32_t _debugMode7StartX = 0;
	int32_t _debugMode7StartY = 0;
	int32_t _debugMode7EndX = 0;
	int32_t _debugMode7EndY = 0;

	bool _needFullFrame = false;

	void RenderSprites(const uint8_t priorities[4]);

	template<bool hiResMode>
	void GetTilemapData(uint8_t layerIndex, uint8_t columnIndex);

	template<bool hiResMode, uint8_t bpp, bool secondTile = false>
	void GetChrData(uint8_t layerIndex, uint8_t column, uint8_t plane);

	void GetHorizontalOffsetByte(uint8_t columnIndex);
	void GetVerticalOffsetByte(uint8_t columnIndex);
	void FetchTileData();

	void RenderMode0();
	void RenderMode1();
	void RenderMode2();
	void RenderMode3();
	void RenderMode4();
	void RenderMode5();
	void RenderMode6();
	void RenderMode7();

	void RenderBgColor();

	template<uint8_t layerIndex, uint8_t bpp, uint8_t normalPriority, uint8_t highPriority, uint16_t basePaletteOffset = 0>
	__forceinline void RenderTilemap();
	
	template<uint8_t layerIndex, uint8_t bpp, uint8_t normalPriority, uint8_t highPriority, uint16_t basePaletteOffset, bool hiResMode>
	__forceinline void RenderTilemap();

	template<uint8_t layerIndex, uint8_t bpp, uint8_t normalPriority, uint8_t highPriority, uint16_t basePaletteOffset, bool hiResMode, bool applyMosaic>
	__forceinline void RenderTilemap();

	template<uint8_t layerIndex, uint8_t bpp, uint8_t normalPriority, uint8_t highPriority, uint16_t basePaletteOffset, bool hiResMode, bool applyMosaic, bool directColorMode>
	void RenderTilemap();

	template<uint8_t bpp, bool directColorMode, uint8_t basePaletteOffset>
	__forceinline uint16_t GetRgbColor(uint8_t paletteIndex, uint8_t colorIndex);

	__forceinline bool IsRenderRequired(uint8_t layerIndex);

	template<uint8_t bpp>
	__forceinline uint8_t GetTilePixelColor(const uint16_t chrData[4], const uint8_t shift);

	template<uint8_t layerIndex, uint8_t normalPriority, uint8_t highPriority>
	__forceinline void RenderTilemapMode7();

	template<uint8_t layerIndex, uint8_t normalPriority, uint8_t highPriority, bool applyMosaic>
	__forceinline void RenderTilemapMode7();

	template<uint8_t layerIndex, uint8_t normalPriority, uint8_t highPriority, bool applyMosaic, bool directColorMode>
	void RenderTilemapMode7();

	__forceinline void DrawMainPixel(uint8_t x, uint16_t color, uint8_t flags, SnesHdPixelData hdData = {});
	__forceinline void DrawSubPixel(uint8_t x, uint16_t color, uint8_t priority, SnesHdPixelData hdData = {});


	void ApplyColorMath();
	void ApplyColorMathToPixel(uint16_t &pixelA, uint16_t pixelB, int x, bool isInsideWindow);
	
	template<bool forMainScreen>
	void ApplyBrightness();

	void ConvertToHiRes();
	void ApplyHiResMode();

	template<uint8_t layerIndex>
	bool ProcessMaskWindow(uint8_t activeWindowCount, int x);

	void ProcessWindowMaskSettings(uint8_t value, uint8_t offset);

	void UpdateVramReadBuffer();
	uint16_t GetVramAddress();

	void SendFrame();

	bool IsDoubleHeight();
	bool IsDoubleWidth();

	bool CanAccessCgram();
	bool CanAccessVram();

	void EvaluateNextLineSprites();
	void FetchSpriteData();
	__forceinline void FetchSpritePosition(uint8_t oamAddress);
	void FetchSpriteAttributes(uint16_t oamAddress);
	void FetchSpriteTile(bool secondCycle);

	void UpdateOamAddress();
	uint16_t GetOamAddress();
	
	void RandomizeState();

	__noinline void DebugProcessMode7Overlay();
	__noinline void DebugProcessMainSubScreenViews();

	__noinline void FillInterlacedFrame();

public:
	SnesPpu(Emulator* emu, SnesConsole* console);
	virtual ~SnesPpu();

	void PowerOn();
	void Reset();

	void RenderScanline();

	void DrawHdBackgroundLine( int scanline, int scale, bool isForeground, int bgScrollX, 
										int bgScrollY, uint32_t* hdOutputBuffer, uint8_t* hdOpacityMask);


	uint32_t GetFrameCount();
	uint16_t GetRealScanline();
	uint16_t GetVblankEndScanline();
	uint16_t GetScanline();
	uint16_t GetCycle();
	uint16_t GetNmiScanline();
	uint16_t GetVblankStart();

	SnesPpuState GetState();
	SnesPpuState& GetStateRef();
	void GetState(SnesPpuState &state, bool returnPartialState);

	bool ProcessEndOfScanline(uint16_t& hClock);
	bool IsInOverclockedScanline();
	void UpdateSpcState();
	void UpdateNmiScanline();
	uint16_t GetLastScanline();

	bool IsHighResOutput();
	uint16_t* GetScreenBuffer();
	uint16_t* GetPreviousScreenBuffer();
	uint8_t* GetVideoRam();
	uint8_t* GetCgRam();
	uint8_t* GetSpriteRam();

	void DebugSendFrame();

	void SetLocationLatchRequest(uint16_t x, uint16_t y);
	void ProcessLocationLatchRequest();
	void LatchLocationValues();
	
	uint8_t Read(uint16_t addr);
	void Write(uint32_t addr, uint8_t value);

	void Serialize(Serializer &s) override;
 

	SnesHdPixelData* GetHdScreenBuffer() { return _readyHdBuffer; }
	SnesHdPixelData* GetHdSubScreenBuffer() { return _hdSubScreenBuffer; }
	SnesHdPixelData* GetHdSubScreenOutputBuffer() { return _readyHdSubBuffer; }
	// Buffer des sprites en second plan (sous un sprite plus prioritaire)
	SnesHdPixelData* GetHdSpriteBehindBuffer() { return _hdSpriteBufferBehind; }
	SnesHdPixelData* GetHdBehindScreenBuffer() { return _readyHdBehindBuffer; }
	// Diorama SNES (doc 59) : releve par source de la frame prete (239 lignes x 5 sources x 256), nullptr si pas de releve
	const SnesHdDioPixel* GetHdDioBuffer() const { return _hdDioReadyBuf; }
	const uint16_t* GetHdDioBackdrop() const { return _hdDioBackdrop[_hdDioReady]; }
	const uint8_t* GetCurrentSpritePriorities() const { return _readySpritePriorities; }
	const uint16_t* GetColorWindowPreMathBuffer() const { return _readyCwPreMath; }
	const SnesHdM7LineCapture* GetMode7LineCapture() const { return _m7Capture[_m7CapReady]; }
	const uint32_t* GetMode7CellHashes() const { return _m7CellsOk[_m7CapReady] ? _m7Cells[_m7CapReady] : nullptr; }


	void ScanSpritesForHdAdditions(SnesHdPackData* pack);
	 
};