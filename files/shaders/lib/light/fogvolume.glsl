#ifndef OPENMW_ONCE_FOGVOLUME
#define OPENMW_ONCE_FOGVOLUME
// The volume never reaches past this.
const float FOG_VOLUME_FAR = 8192.0;
// The slices grow from this depth.
const float FOG_VOLUME_NEAR = 64.0;
// Fine cells per spread cell, along each axis.
const int FOG_SPREAD_STEP = 4;

/// Where the slices start for a near plane.
float fogVolumeNear(float near)
{
    return max(near, FOG_VOLUME_NEAR);
}

/// Where the volume ends for a fog range.
float fogVolumeFar(float end, float near)
{
    return max(min(end, FOG_VOLUME_FAR), 2.0 * near);
}

/// View depth of a slice boundary.
float fogSliceDepth(float slice, float slices, float near, float far)
{
    return near * pow(far / near, slice / slices);
}

/// The slice boundary at a view depth.
float fogSliceAt(float depth, float slices, float near, float far)
{
    return slices * log(max(depth, near) / near) / log(far / near);
}

/// A water slice boundary's depth; boundaries start at the eye.
float fogWaterDepth(float slice, float slices, float near, float far)
{
    return near * (pow(far / near + 1.0, slice / slices) - 1.0);
}

/// The water slice boundary at a view depth.
float fogWaterSliceAt(float depth, float slices, float near, float far)
{
    return slices * log(max(depth, 0.0) / near + 1.0) / log(far / near + 1.0);
}
#endif
