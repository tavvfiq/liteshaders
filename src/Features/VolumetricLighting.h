// Volumetric Lighting (port of Bottled Shaders src/Features/VolumetricLighting.cpp, GPL-3.0): entry points other
// modules need. See VolumetricLighting.cpp.
#pragma once

// ImageSpaceShaders: the feature is on, so the replica ISApplyVolumetricLighting / ISCompositeLensFlareVolumetricLighting
// pixel shaders replace vanilla (whatever the Linear Lighting state)
bool VolumetricLighting_ReplicasWanted();
