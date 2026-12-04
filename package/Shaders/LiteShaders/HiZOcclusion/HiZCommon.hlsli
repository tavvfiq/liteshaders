// HiZCommon.hlsli: depth convention of the HiZ Occlusion pyramid (port of Bottled Shaders features/HiZ Occlusion,
// GPL-3.0). REVERSE_Z is defined by src/Features/HiZOcclusion.cpp when the z-prepass depth copy is a float (Reverse-Z)
// target: "farthest" is then the smaller depth. The one place the two conventions differ.
#ifndef HIZ_COMMON_HLSLI
#define HIZ_COMMON_HLSLI

float FarthestDepth(float a, float b)
{
#ifdef REVERSE_Z
	return min(a, b);
#else
	return max(a, b);
#endif
}

#endif  // HIZ_COMMON_HLSLI
