# 03 – SNES (`snes_hires.txt`)

Référence complète : doc projet **20** (balises SNES), **29** (`29_schema_balises_snes.json` : schéma machine de toutes les balises, paramètres, types, valeurs), docs dépôt `docs/claude/03_Format_HdPack.md`, `04_Rendu_Priorites.md` (Z, color math), `07_Mode7_HD.md`, `08_ColorWindow.md`, `09_2DOverlay.md`, `10_Mode7_Camera_3D.md`, `11_GPU_3D.md`. Code : `Core/SNES/HdPacks/SnesHdPackLoader.cpp`.

**Pièges** : `<ver>`, `<bgm>`, `<sfx>` ne sont **pas** lus sur SNES (musique : `<msuToOgg>`). Palettes de `<tile>` en **décimal**. La casse de certaines balises compte : une balise mal casée est ignorée sans message (préférer la casse des exemples).

## Structure et tiles
- `<scale>`, `<overscan>`, `<patch>`, `<img>`, `<include>`, `<alias>`.
- `<tile>hash,palette,image,x,y[,ignoreColorMath[,defaultPalette]]` (image `disable` / `blank` = masquer) ; `<tile_hflip|vflip|hvflip>` ; `<addition>` ; `<disableTile>`.
- `<disableOriginalTiles>`, `<disableOriginalSprites>`, `<disableBg1>`…`<disableBg4>`, `<disableSubLayer>`, `<setLayersOrder>`.
- Color math : `<disableColorMath>`, `<disableColorMathWindow>`, `<disableAllColorMathWindow>`, condition `colorWindow` (doc dépôt 08).

## Fonds et effets 2D
- `<background>nom,luminosité,scrollX,scrollY,zindex,offsetX,offsetY,masterLayer,tileX,tileY,framesBetweenSteps,reverse,alpha,operator,widescreen[,ramx=][,ramy=]` (`masterLayer` = couche BG dont le défilement est suivi).
- `[cond]<2DOverlay>effets\fichier.json,Z=95,Layer=0..4,SpeedX=,SpeedY=,Alpha=,FieldW=,FieldH=` (`Layer` 1–4 = couche BG d'ancrage). Types : `particles`, `distortion`, `rays`, `plainscreen`, `ellipse`, `shadows`, `clouds`, `fog`, `aurora`, `torchlight`, `flare`, `smoke`, `magicfog` (fiche 05).
- `<2DLiquid>`, `<2DTexture>`, `<2DReflect>` (avec `zindex=` au lieu de `prio=`), `<2DPerspective>`, `<2DSpriteLight>` (hash de tile HD), `<Ignore2DOverlays>{ }`, `<spritelight>`, `<nolightfxonsprite>`, `<noliquidreflect>`.
- `<LoadingScreen>`, `<video>` (z-buffer HD, défaut 99), `<msuToOgg>`, `<widescreen>off|mode7|all`.

## Mode 7 HD et 3D
| Balise | Rôle | Doc |
|---|---|---|
| `<m7img>`, `<m7tiles>` | carte Mode 7 HD (image entière ou tiles) | dépôt 07 |
| `<m7relief>`, `<m7billboard>`, `<m7effect>`, `<m7liquidbackground>` | relief, panneaux, effets (glow, reflets, chaleur…), liquide | 07, 10, atelier `AtelierM7Effect.html` |
| `<m7material>`, `<m7light>`, `<m7ambient>` | matériaux et lumières | 07, 11 |
| `<m7model>` | modèles `.obj` / glTF dans le monde Mode 7 ; `sprite=` / `spriteimage=PNG` : remplace des sprites (karts 3D), `heading=motion|camera|$expr` | 10, 11 |
| `<m7world>`, `<m7skybox>` | monde 3D complet (modèle glTF/OBJ) à la place de la texture Mode 7, caméra du jeu ; options `fit=`, `sizex/sizey=`, `floor=off`, `stabilize=`, `lighting=`, `shadow=`, `distance=` (texels, objets lointains affichés au-delà de la limite du jeu) ; ciel 3D | 10 |
| `<m7CameraDebug>` | poteaux de contrôle de la caméra reconstruite | 10 |
| `<gpu3d>` | moteur OpenGL (et condition `[gpu3d]`) | 11 |
| `<3DParticles>` | particules dans le monde Mode 7 (`particles3d`, `stretch=`) | 10, atelier `Atelier3DParticles.html` |
| `<frontof3d>{ }` | éléments 2D devant la 3D (HUD) | 12 |

## Diorama HD-2D (doc 59, étape 1 : side, compile non testé)
- Mêmes balises que le diorama NES (fiche 06) ; propres au SNES : `<DioramaLayer>bgN,layer=0..3|fixed|off[,prio=0|1]`, `<DioramaSprites>layer=…[,prio=0..3 | tile=HASH[,palette=N]]` (ou bloc `{ <tile>HASH }`), `<Diorama>…,ref=bgN` (repère du monde) ou `refx=$expr,refy=$expr`. Diagnostic : `<Diorama>…,debuglayers=on`, `debugpixel=X:Y|…|sprite`, `debugmaterial=on` ; `rowcache=off` coupe les couches incrémentales (lignes inchangées reprises). Niveaux topDown : `<DioramaView>topDown,h0=..h3=[,levelocclusion=off]`, `<DioramaDepth>…,ramp=on` (fiche 06). `<background>…,wide=N,tall=N` : fond de L0 prolongé depuis son PNG au-delà de l'écran (pixels SNES ; sol de Zelda 3 : `<DioramaLayer>bg2,layer=0`).
- Vue neutre (`yaw=0,pitch=0`) = image 2D. Coupé en Mode 7, modes 5/6 (512 px) et widescreen. Journal `[HD-SNES-DIORAMA]`.

## RAM
- `<watchmemoryaddress>nom,adresse[,1|2][,signed][,vram|oam|cgram|aram]` : adresses 24 bits (WRAM `7E0000`–`7FFFFF` ; les miroirs `00:0000–1FFF` désignent `7E:0000–1FFF`).
- Conditions : `memoryCheck`, `memoryCheckConstant` et leurs variantes préfixées `vram`, `ppu`, `oam`, `cgram`, `aram` ; `frameRange`, `tileAtPosition`, `spriteAtPosition`, `tileNearby`, `spriteNearby`.

## Variables de chemin (`<setVariable>`, doc 57)

- `[cond]<setVariable>nom,chemin.png` puis `[cond]<background>$nom,…` : le PNG du fond suit la valeur courante de `$nom` (règle vraie la plus basse gagne, voir 01_principes).
- Journal : `[HD-VAR] $nom = chemin` à chaque changement.
- `[cond]<setTexture>texture.png,scalex=100,scaley=100[,speedx=,speedy=,frames=,framedelay=,wave=,wavey=,wavelen=,wavespeed=,alpha=]{ <tile>HASH,palette|* … }` (30/11, non compilé) : les tiles de BG listées (avec ou sans `<tile>` HD) prennent une texture **calée sur le monde** (continue, défile avec le BG ; scalex=100 = 1 texel par pixel HD), animée (défilement, images empilées, ondulation : eau, lave). Matériau dans le diorama (01/12) : `normal=`, `roughness=` (PNG ou nombre), `ao=`, `nstrength=`, `aostrength=`, `specular=`, `normaly=dx` ; éclairé par les `<DioramaLight>`. Détail dans `docs/claude/03_Format_HdPack.md`.
