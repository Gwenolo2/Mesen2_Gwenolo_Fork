#pragma once
#include "pch.h"
#include <memory>
#include <vector>
#include "Gameboy/HdPacks/GbHdPackLoader.h"
#include "NES/HdPacks/OggMixer.h"
#include "Shared/Emulator.h"
#include "Shared/Audio/SoundMixer.h"
#include "Shared/MessageManager.h"

// Musique et effets OGG des packs HD Game Boy (<bgm>, <play_conditional_bgm>, <sfx>, <play_conditional_sfx>), comme le NES.
// Le filtre HD evalue les conditions a chaque image : la piste voulue va dans GbHdPackData::BgmRequest,
// et un bit par regle SFX (ordre du fichier) va dans GbHdPackData::SfxCondMask.
// Update() est appele une fois par image sur le thread de l'emulation (Gameboy::RunFrame), le meme que le
// mixage (SoundMixer::PlayAudioBuffer) : l'OggMixer, sans verrou, n'est donc jamais touche par deux threads.
class GbHdAudio
{
private:
	struct SfxRuleState
	{
		bool Active = false;
		int FalseFrames = 0;
	};

	Emulator* _emu = nullptr;
	const GbHdPackData* _pack = nullptr;
	std::unique_ptr<OggMixer> _mixer;
	int32_t _current = -1; // demande en cours de lecture : (piste << 1) | boucle, -1 = rien
	std::vector<SfxRuleState> _sfxStates;

	void StartSfx(const GbHdConditionalSfx& rule, int tag)
	{
		auto it = _pack->SfxFiles.find(rule.SfxId);
		if(it != _pack->SfxFiles.end()) {
			_mixer->PlaySfxTagged(it->second, tag, rule.Loop);
		}
	}

	// Regle SFX i : tag = i + 1 (0 = non utilise ici). Meme logique que HdAudioDevice::PlayAdditionalSfx_IfNeeded (NES).
	void UpdateSfxRules()
	{
		const size_t count = _pack->ConditionalSfxs.size();
		if(count == 0) {
			return;
		}
		if(_sfxStates.size() != count) {
			_sfxStates.assign(count, SfxRuleState());
		}
		const uint64_t mask = _pack->SfxCondMask ? _pack->SfxCondMask->load(std::memory_order_relaxed) : 0;

		for(size_t i = 0; i < count; i++) {
			const GbHdConditionalSfx& rule = _pack->ConditionalSfxs[i];
			SfxRuleState& state = _sfxStates[i];
			const int tag = (int)i + 1;
			const bool condMet = i < 64 && ((mask >> i) & 1) != 0;

			if(condMet) {
				state.FalseFrames = 0;
				if(!state.Active) {
					// front montant : nouvelle instance si la regle le permet
					state.Active = true;
					const int alive = _mixer->CountSfxTagged(tag);
					const bool canStart = rule.Multi ? (alive < rule.Max) : (alive == 0);
					if(canStart) {
						StartSfx(rule, tag);
					}
				}
				_mixer->SetSfxTaggedLoop(tag, rule.Loop);
			} else if(state.Active) {
				state.FalseFrames++;
				if(state.FalseFrames > rule.Gap) {
					// condition tombee : arret immediat (autostop) ou fin de cycle puis lecture jusqu'a la fin
					state.Active = false;
					state.FalseFrames = 0;
					if(rule.AutoStop && !rule.Multi) {
						_mixer->StopSfxTagged(tag);
					} else {
						_mixer->SetSfxTaggedLoop(tag, false);
					}
				}
			}
		}
	}

public:
	GbHdAudio(Emulator* emu, const GbHdPackData* pack) : _emu(emu), _pack(pack)
	{
		_mixer.reset(new OggMixer());
		_mixer->SetBgmVolume(128);
		_mixer->SetSfxVolume(128);
		_emu->GetSoundMixer()->RegisterAudioProvider(_mixer.get());
	}

	~GbHdAudio()
	{
		_emu->GetSoundMixer()->UnregisterAudioProvider(_mixer.get());
	}

	void Update()
	{
		UpdateSfxRules();

		const int32_t req = _pack->BgmRequest ? _pack->BgmRequest->load(std::memory_order_relaxed) : -1;
		if(req == _current) {
			return; // meme piste (ou rien) : on laisse jouer, sans redemarrer
		}
		_current = req;
		if(req < 0) {
			_mixer->StopBgm();
			return;
		}
		const int trackId = req >> 1;
		const bool loop = (req & 1) != 0;
		auto it = _pack->BgmFiles.find(trackId);
		if(it == _pack->BgmFiles.end()) {
			MessageManager::Log("[HD-GB-AUDIO] piste " + std::to_string(trackId >> 8) + "," + std::to_string(trackId & 0xFF) + " sans <bgm> correspondant");
			_mixer->StopBgm();
			return;
		}
		_mixer->SetPlaybackOptions(loop ? 1 : 0);
		_mixer->Play(it->second.Filename, false, 0, it->second.LoopPosition);
		_mixer->SetPlaybackOptions(loop ? 1 : 0);
	}
};
