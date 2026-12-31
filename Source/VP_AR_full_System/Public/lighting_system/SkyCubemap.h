#pragma once

#include "CoreMinimal.h"

class UTextureCube;
struct FSkyPanorama;

/** The cube map of a Sky Light and the values needed to use it. */
struct FSkyCubemap
{
    UTextureCube* Texture = nullptr;

    /** The texture stores brightness / Scale, so that its values lie between 0
     *  and 1. The intensity of the Sky Light has to include this factor. */
    float Scale = 1.0f;

    /** Mean luminance over all directions, in the units of the panorama. */
    float MeanLuminance = 0.0f;
};

/**
 * Converts the panorama of the lighting node to a cube map.
 *
 * A Sky Light reads its light from a cube map: six square images, one for each
 * side of a cube around the scene. Every pixel of the cube is a direction, and
 * the panorama is read in that direction.
 *
 * StageRotation   rotation of the stage frame in the world
 * FaceSize        width of one side in pixels
 */
FSkyCubemap BuildSkyCubemap(const FSkyPanorama& Panorama, const FQuat& StageRotation, int32 FaceSize);
