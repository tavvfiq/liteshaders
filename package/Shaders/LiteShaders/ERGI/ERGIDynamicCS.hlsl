// ERGIDynamicCS.hlsl: ER GI Volume moving-light pass (src/Features/ERGIVolume.cpp InjectDynamic).
// What: the static inject pass compiled for the 64 x 64 x 32 moving-light volume (LS_ERGI_DYNAMIC): every texel
// rewritten every frame from at most 16 moving lights (carried torches, spells), nearest to the eye first.
// Why a second volume: the static one updates 1/8 of its planes per frame, which would smear a moving light.
#define LS_ERGI_DYNAMIC
#include "LiteShaders/ERGI/ERGIInjectCS.hlsl"
