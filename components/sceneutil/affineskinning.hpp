#ifndef OPENMW_COMPONENTS_SCENEUTIL_AFFINESKINNING_HPP
#define OPENMW_COMPONENTS_SCENEUTIL_AFFINESKINNING_HPP

#include <osg/Matrixf>
#include <cmath>
#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#endif

namespace SceneUtil
{
    // Row-parallel affine transform adapted from ItsThatNova's Fork of Horripilation
    // (65158c21ebc4b52cd070b0dfa86e53a2b48c0b7b).
    // Keep OpenMW's scalar semantics for projective/nonfinite matrices and inputs.
    // The caller retains the existing CPU/GPU buffers, pose lock and tangent validation.
    class AffineSkinning
    {
    public:
        AffineSkinning(const osg::Matrixf& matrix, bool finiteAffine)
            : mMatrix(matrix)
#if defined(__x86_64__) || defined(_M_X64)
            , mUseSimd(finiteAffine)
#endif
        {
#if defined(__x86_64__) || defined(_M_X64)
            if (mUseSimd)
            {
                const float* p = mMatrix.ptr();
                mRows[0] = _mm_loadu_ps(p);
                mRows[1] = _mm_loadu_ps(p + 4);
                mRows[2] = _mm_loadu_ps(p + 8);
                mRows[3] = _mm_loadu_ps(p + 12);
            }
#else
            (void)finiteAffine;
#endif
        }

        osg::Vec3f position(const osg::Vec3f& v) const
        {
#if defined(__x86_64__) || defined(_M_X64)
            if (mUseSimd && finite(v))
                return toVec3(_mm_add_ps(rotate(v), mRows[3]));
#endif
            return mMatrix.preMult(v);
        }

        osg::Vec3f direction(const osg::Vec3f& v) const
        {
#if defined(__x86_64__) || defined(_M_X64)
            if (mUseSimd && finite(v))
                return toVec3(rotate(v));
#endif
            return osg::Matrixf::transform3x3(v, mMatrix);
        }

    private:
        const osg::Matrixf& mMatrix;
#if defined(__x86_64__) || defined(_M_X64)
        bool mUseSimd;
        __m128 mRows[4];

        static bool finite(const osg::Vec3f& v)
        {
            return std::isfinite(v.x()) && std::isfinite(v.y()) && std::isfinite(v.z());
        }

        __m128 rotate(const osg::Vec3f& v) const
        {
            return _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(v.x()), mRows[0]),
                                  _mm_mul_ps(_mm_set1_ps(v.y()), mRows[1])),
                _mm_mul_ps(_mm_set1_ps(v.z()), mRows[2]));
        }

        static osg::Vec3f toVec3(__m128 value)
        {
            // Never write a fourth float into the next element of a Vec3Array.
            float lanes[4];
            _mm_storeu_ps(lanes, value);
            return osg::Vec3f(lanes[0], lanes[1], lanes[2]);
        }
#endif
    };
}

#endif
