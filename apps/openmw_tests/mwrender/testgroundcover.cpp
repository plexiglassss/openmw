#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <apps/openmw/mwrender/groundcover.hpp>

namespace
{
    std::string readShader(const char* name)
    {
        const std::filesystem::path path
            = std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files" / "shaders" / "compatibility" / name;
        std::ifstream stream(path);
        std::stringstream buffer;
        buffer << stream.rdbuf();
        return buffer.str();
    }

    TEST(MWRenderGroundcover, matches_grass_placement)
    {
        ESM::CellRef ref;
        ref.blank();
        ref.mScale = 1.5f;
        ref.mPos.pos[0] = 12.f;
        ref.mPos.pos[1] = -23.f;
        ref.mPos.pos[2] = 34.f;
        const auto check = [&](const osg::Vec3f& angles, const osg::Matrixd& expected) {
            SCOPED_TRACE(testing::Message() << angles.x() << ',' << angles.y() << ',' << angles.z());
            for (int axis = 0; axis < 3; ++axis)
                ref.mPos.rot[axis] = angles[axis];
            const auto [matrix, stretch] = MWRender::Groundcover::GroundcoverEntry(ref).placement();
            if (angles.x() == 0.f || angles.y() == 0.f || angles.z() == 0.f)
            {
                EXPECT_EQ(stretch, 1.f);
            }
            EXPECT_EQ(matrix.getTrans(), osg::Vec3d(12., -23., 34.));
            for (int axis = 0; axis < 3; ++axis)
            {
                osg::Vec3d basis;
                basis[axis] = 1.;
                const osg::Vec3d wanted = (basis * expected) * ref.mScale + ref.mPos.asVec3();
                EXPECT_NEAR((basis * matrix - wanted).length(), 0., 1e-6);
            }
            const double radius = std::sqrt(3.) * ref.mScale * stretch;
            for (unsigned corner = 0; corner < 8; ++corner)
            {
                const osg::Vec3d point(corner & 1 ? 1. : -1., corner & 2 ? 1. : -1., corner & 4 ? 1. : -1.);
                EXPECT_LE((point * matrix - matrix.getTrans()).length(), radius + 1e-6);
            }
        };
        check(osg::Vec3f(), osg::Matrixd::identity());
        for (int axis = 0; axis < 3; ++axis)
        {
            osg::Vec3f angles;
            angles[axis] = 0.3f;
            osg::Vec3d direction;
            direction[axis] = -1.;
            check(angles, osg::Matrixd::rotate(0.3f, direction));
        }
        // OpenGL's groundcover shader supplies this compound rotation.
        check(osg::Vec3f(0.2f, 0.3f, 0.4f),
            osg::Matrixd(0.9027862394, -0.3816559021, 0.3461022027, 0., 0.4261017813, 0.9027010964, -0.0597327596, 0.,
                -0.2896294776, 0.1986693308, 0.9362933636, 0., 0., 0., 0., 1.));
        check(osg::Vec3f(-0.2f, 0.3f, 0.4f),
            osg::Matrixd(0.8570601132, -0.3816559021, 0.1982820679, 0., 0.3179493226, 0.9027010964, 0.2898947376, 0.,
                -0.2896294776, -0.1986693308, 0.9362933636, 0., 0., 0., 0., 1.));
    }

    TEST(MWRenderGroundcover, dithers_its_fade)
    {
        const std::string fragment = readShader("groundcover.frag");
        ASSERT_FALSE(fragment.empty());
        // Screen-keyed ranks match between prepass and colour.
        EXPECT_NE(fragment.find("#include \"lib/util/dither.glsl\""), std::string::npos);
        EXPECT_NE(fragment.find("fadeSampleMask(gl_FragCoord.xy"), std::string::npos);
        // Above one sample the fade covers samples, not pixels.
        EXPECT_NE(fragment.find("gl_SampleMask[0] = kept"), std::string::npos);
        const std::size_t vulkan = fragment.find("min(@groundcoverFadeEnd, far)");
        EXPECT_NE(vulkan, std::string::npos);
    }
}
