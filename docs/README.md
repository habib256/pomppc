# Où lire quoi

Chemins relatifs à la racine du dépôt. Les chantiers ouverts : `docs/chantiers/`, indexés par `TODO.md`.

| Sujet | Fichier |
|---|---|
| Transmission à une autre IA, séance M4 du 4–5/11 | [`docs/reprise-2026-11-05.md`](reprise-2026-11-05.md) |
| Ce qui est fini (lots, versions du protocole, mesures) | `CHANGELOG.md` |
| Vitesse sur le PC x86-64 (profils, leviers, chiffres) | `docs/vitesse-doom3-x86.md`, `docs/binaire-rapide-x86.md` (PGO, empreinte de la série) |
| Parité et vitesse sur le M4 | `docs/parite-m4-2510.md`, `docs/parite-arm64-0031-0035.md`, `docs/jit-m4-2026-10-05.md`, `docs/profil-m4-0211.md`, `docs/tcg-zone-froide-arm64.md`, `docs/re/ut-attente-m4.md`, `docs/etat-des-hotes.md` §3 |
| Allègement du plugin de l'invité | `docs/plugin-allegement.md`, `docs/d3-plugin-x86.md`, `docs/plugin-stpatch.md` (prototype de deltas cull/stencil) |
| Base QEMU : passage de 11.1.2 à 11.1.4 (04/12/2026), correctifs amont, preuves, marche à suivre sur le M4 | [`docs/qemu-11.1.4.md`](qemu-11.1.4.md) ; série et portages : `patches/README.md` |
| Processeur émulé : relevés, patches, A/B | `docs/tcg-g4.md`, `docs/flottant-rapide.md`, `docs/ppc32-mttcg.md`, `docs/anatomie-ppc32.md`, `docs/smp-coeurs.md` |
| Matrice de jeux (A3) : lancer, preuves, références, pièges | `docs/matrice-jeux.md` |
| Banc d'endurance, gels et épreuves de fiabilité | `docs/endurance.md`, `docs/gel-doom3-baddisplay.md`, `docs/epreuve-gpu-bloque.md`, `docs/metrologie-boot.md` |
| Quartz Extreme | `docs/quartz-extreme.md` |
| Frontal, app macOS, publication | `frontend/README.md`, `docs/publier-macos.md`, `docs/publier-linux.md` (AppImage, CI), `docs/publier-windows.md` (zip expérimental), `docs/notes-version-*.md` |
| Architecture, rétro-ingénierie, offsets, boucle de dev | `docs/architecture.md`, `docs/gpu-3d-tiger.md`, `docs/re/README.md` |
| Protocole : contrat courant v22 ; historique v7 → v21 (pas de document propre à la v22, ATI combine3) ; les volets A4 `protocole-v23-*` sont entrés en capacités, sans v23 | `docs/protocole.md`, `docs/protocole-v*.md` |
| Backend GL et attente de l'invité ; textures | `docs/backend-gl-attente.md`, `docs/backend-gl-unites-fixes.md`, `docs/pagination-textures.md` |
| Son ; réseau ; tablette ; OS 9 | `docs/audio-stabilite.md` ; `docs/internet-tiger.md` ; `docs/tablette-tiger-10.4.11.md` ; `docs/os9-optimisations-cpu.md` |
| Traducteur de second niveau (arrêté sur chiffres le 22/10) ; plugin vers l'hôte (arrêté le 23/10) | `docs/plan-traducteur-rapide.md`, `docs/plan-plugin-hote.md` |
| Bug hunts (22/09, 29/09 passes 1-4) | `docs/bug-hunt-2026-09-*.md` |
| Feuille de route de fond (OpenGL 1.5, QE, Core Image) | `docs/roadmap-opengl15.md` |
| Core Image : activation GPU, programmes ARB, pbuffers RGBA8 et recette PC ; son iTunes | `docs/chantiers/coreimage.md` |
| Identité NVIDIA de compatibilité Core Image : tables Tiger et limites | `docs/re/coreimage-renderer.md` |
| Références externes (kext Tiger, IOGraphics, virtio-gpu) ; étude d'origine du GPU | `docs/references-ingenierie.md`, `docs/gpu-tiger-4060ti.md` |
