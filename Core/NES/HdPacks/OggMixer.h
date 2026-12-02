#pragma once
#include "pch.h"
#include "Shared/Interfaces/IAudioProvider.h"

class OggReader;

class OggMixer : public IAudioProvider
{
private:
	struct SfxInstance
	{
		shared_ptr<OggReader> Reader;
		int Tag; // 0 = son joue par le jeu (registre $4106) ; > 0 = regle <play_conditional_sfx>
	};

	shared_ptr<OggReader> _bgm;
	vector<SfxInstance> _sfx;

	uint32_t _sampleRate = 0;
	uint8_t _bgmVolume = 0;
	uint8_t _sfxVolume = 0;
	
	bool _paused = false;

public:
	OggMixer();
	virtual ~OggMixer() = default;

	void SetSampleRate(int sampleRate);
	
	void Reset(uint32_t sampleRate);
	bool Play(string filename, bool isSfx, uint32_t startOffset, uint32_t loopPosition);
	// Lecture depuis un fichier OGG deja en memoire (precharge par HdPackData::LoadAsync)
	bool Play(shared_ptr<vector<uint8_t>> audioData, bool isSfx, uint32_t startOffset, uint32_t loopPosition);

	// Effets lies a une regle <play_conditional_sfx> : chaque instance porte le numero de sa regle
	bool PlaySfxTagged(string filename, int tag, bool loop);
	bool PlaySfxTagged(shared_ptr<vector<uint8_t>> audioData, int tag, bool loop);
	int CountSfxTagged(int tag);
	void StopSfxTagged(int tag);
	void SetSfxTaggedLoop(int tag, bool loop);

	void SetPlaybackOptions(uint8_t options);
	void SetPausedFlag(bool paused);
	void StopBgm();
	void StopSfx();
	void SetBgmVolume(uint8_t volume);
	void SetSfxVolume(uint8_t volume);
	bool IsBgmPlaying();
	bool IsSfxPlaying();
	int32_t GetBgmOffset();

	void MixAudio(int16_t* out, uint32_t sampleCount, uint32_t sampleRate) override;

	bool GetOptions();

	//switched to public by gwenolo:
	uint8_t _options = 0;

};
