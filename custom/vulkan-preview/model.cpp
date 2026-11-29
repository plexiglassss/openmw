// SPDX-License-Identifier: GPL-3.0-or-later
#include "model.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>

#include <osgDB/Registry>
#include <components/nif/data.hpp>
#include <components/nif/extra.hpp>
#include <components/nif/niffile.hpp>
#include <components/nif/node.hpp>
#include <components/nif/property.hpp>
#include <components/nif/texture.hpp>
#include <components/vfs/bsaarchive.hpp>
#include <components/vfs/filesystemarchive.hpp>
#include <components/vfs/manager.hpp>

namespace Preview
{
    namespace
    {
        [[noreturn]] void unsupported(const Nif::Record& record, std::string_view reason)
        {
            throw std::runtime_error("Unsupported preview feature in " + record.mRecordName + " record "
                + std::to_string(record.mRecordIndex) + ": " + std::string(reason));
        }

        void jsonString(std::ostream& out, std::string_view text)
        {
            out << '"';
            for (unsigned char c : text)
            {
                if (c == '"' || c == '\\')
                    out << '\\' << c;
                else if (c < 0x20)
                    out << "\\u00" << "0123456789abcdef"[c >> 4] << "0123456789abcdef"[c & 15];
                else
                    out << c;
            }
            out << '"';
        }

        // Same lookup order as current ResourceHelpers::correctTexturePath:
        // strip a leading exporter path, try DDS first, then original extension,
        // then filenames directly in the primary textures directory.
        VFS::Path::Normalized texturePath(std::string_view filename, const VFS::Manager& vfs)
        {
            VFS::Path::Normalized input(filename);
            std::string value(input.value());
            bool prefixed = false;
            for (std::string_view directory : {"textures/", "bookart/"})
            {
                std::size_t offset = 0;
                while ((offset = value.find(directory, offset)) != std::string::npos)
                {
                    if (offset == 0 || value[offset - 1] == '/')
                    {
                        value.erase(0, offset);
                        prefixed = true;
                        break;
                    }
                    ++offset;
                }
                if (prefixed)
                    break;
            }
            if (!prefixed)
                value = "textures/" + value;
            VFS::Path::Normalized original(value), dds(value);
            dds.changeExtension(VFS::Path::ExtensionView("dds"));
            if (vfs.exists(dds))
                return dds;
            if (vfs.exists(original))
                return original;
            const VFS::Path::Normalized fallbackDds
                = VFS::Path::NormalizedView("textures") / dds.filename();
            if (vfs.exists(fallbackDds))
                return fallbackDds;
            const VFS::Path::Normalized fallbackOriginal
                = VFS::Path::NormalizedView("textures") / original.filename();
            if (vfs.exists(fallbackOriginal))
                return fallbackOriginal;
            throw std::runtime_error("Missing base texture: " + std::string(original.value()));
        }

        Texture readTexture(const VFS::Path::Normalized& path, const VFS::Manager& vfs)
        {
            auto stream = vfs.get(path);
            std::string extension(path.extension().value());
            if (extension == "targa")
                extension = "tga";
            auto* reader = osgDB::Registry::instance()->getReaderWriterForExtension(extension);
            if (!reader)
                throw std::runtime_error("No OSG image decoder for ." + extension + "; install its image plugin");
            auto options = osg::ref_ptr<osgDB::Options>(new osgDB::Options("dds_dxt1_detect_rgba ignoreTga2Fields"));
            bool ignoreAlpha = false;
            if (extension == "tga")
            {
                unsigned char header[18]{};
                stream->read(reinterpret_cast<char*>(header), sizeof(header));
                if (stream->gcount() != sizeof(header))
                    throw std::runtime_error("Truncated TGA header: " + std::string(path.value()));
                const int depth = header[2] == 1 || header[2] == 9 ? header[7] : header[16];
                ignoreAlpha = depth == 16 && (header[17] & 15) == 1;
                stream->seekg(0);
            }
            auto result = reader->readImage(*stream, options);
            if (!result.success() || !result.getImage())
                throw std::runtime_error("Image decoding failed: " + std::string(path.value()) + ": " + result.message());
            auto* image = result.getImage();
            if (image->s() <= 0 || image->t() <= 0 || image->r() != 1
                || image->s() > 16384 || image->t() > 16384)
                throw std::runtime_error("Preview needs a 2D base texture no larger than 16384 x 16384");
            if (image->isCompressed())
            {
                switch (image->getPixelFormat())
                {
                    case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
                    case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
                    case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
                    case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
                        break;
                    default:
                        throw std::runtime_error("Preview conversion supports S3TC compressed textures only");
                }
            }
            Texture texture;
            texture.path = path.value();
            texture.source = vfs.getArchive(path);
            texture.width = image->s();
            texture.height = image->t();
            texture.rgba.resize(std::size_t(texture.width) * texture.height * 4);
            // Current OpenMW treats DDS origin as top-left; other images follow
            // their decoder's origin. getColor also handles S3TC on OSG 3.6.
            const bool bottomUp = extension != "dds" && image->getOrigin() == osg::Image::BOTTOM_LEFT;
            for (std::uint32_t y = 0; y < texture.height; ++y)
                for (std::uint32_t x = 0; x < texture.width; ++x)
                {
                    auto color = image->getColor(x, bottomUp ? texture.height - 1 - y : y);
                    if (ignoreAlpha)
                        color.a() = 1.f;
                    for (int c = 0; c < 4; ++c)
                    {
                        if (!std::isfinite(color[c]))
                            throw std::runtime_error("Non-finite decoded texture color");
                        texture.rgba[(std::size_t(y) * texture.width + x) * 4 + c]
                            = static_cast<std::uint8_t>(std::lround(std::clamp(color[c], 0.f, 1.f) * 255.f));
                    }
                }
            return texture;
        }

        struct Material
        {
            osg::Vec4f color{1, 1, 1, 1};
            const Nif::NiTexturingProperty* texturing = nullptr;
            bool vertexColors = true;
        };

        class Loader
        {
            const VFS::Manager& mVfs;
            Model& mModel;
            std::map<std::string, std::size_t> mTextureIndices;
            std::set<const Nif::NiAVObject*> mAncestors;

            void properties(const Nif::NiAVObject& node, Material& material)
            {
                for (const auto& pointer : node.mProperties)
                {
                    if (pointer.empty())
                        continue;
                    const auto& property = *pointer.getPtr();
                    if (!property.mController.empty())
                        unsupported(property, "animated material or texture controller");
                    if (auto* value = dynamic_cast<const Nif::NiMaterialProperty*>(&property))
                        material.color = osg::Vec4f(value->mDiffuse, value->mAlpha);
                    else if (auto* value = dynamic_cast<const Nif::NiTexturingProperty*>(&property))
                    {
                        if (value->mApplyMode != Nif::NiTexturingProperty::ApplyMode::Modulate)
                            unsupported(property, "texture apply mode other than Modulate");
                        for (std::size_t i = 1; i < value->mTextures.size(); ++i)
                            if (value->mTextures[i].mEnabled)
                                unsupported(property, "additional texture stages (glow/detail/bump/decal)");
                        material.texturing = value;
                    }
                    else if (auto* value = dynamic_cast<const Nif::NiAlphaProperty*>(&property))
                    {
                        if (value->useAlphaBlending() || value->useAlphaTesting())
                            unsupported(property, "alpha blending or alpha testing");
                    }
                    else if (auto* value = dynamic_cast<const Nif::NiVertexColorProperty*>(&property))
                        material.vertexColors = value->mVertexMode
                            != Nif::NiVertexColorProperty::VertexMode::VertMode_SrcIgnore;
                    else
                    {
                        const std::string warning = property.mRecordName + " ignored by the unlit, two-sided preview";
                        if (std::find(mModel.warnings.begin(), mModel.warnings.end(), warning) == mModel.warnings.end())
                            mModel.warnings.push_back(warning);
                    }
                }
            }

            void geometry(const Nif::NiGeometry& node, const osg::Matrixf& matrix, const Material& material)
            {
                if (!node.mSkin.empty())
                    unsupported(node, "skeletal skinning");
                if (node.mData.empty() || node.mData->mVertices.empty())
                    throw std::runtime_error("Empty geometry in " + node.mName);
                const auto& data = *node.mData.getPtr();
                Mesh mesh;
                mesh.name = node.mName;
                if (const auto* triangles = dynamic_cast<const Nif::NiTriShapeData*>(&data))
                    mesh.indices.assign(triangles->mTriangles.begin(), triangles->mTriangles.end());
                else if (const auto* strips = dynamic_cast<const Nif::NiTriStripsData*>(&data))
                {
                    for (const auto& strip : strips->mStrips)
                        for (std::size_t i = 2; i < strip.size(); ++i)
                        {
                            const auto a = strip[i - 2], b = strip[i - 1], c = strip[i];
                            if (a == b || b == c || c == a)
                                continue;
                            mesh.indices.insert(mesh.indices.end(), {a, i % 2 == 0 ? b : c, i % 2 == 0 ? c : b});
                        }
                }
                else
                    unsupported(node, "geometry is not NiTriShapeData or NiTriStripsData");
                if (mesh.indices.empty() || mesh.indices.size() % 3 != 0)
                    throw std::runtime_error("Invalid triangle list in " + node.mName);
                for (auto index : mesh.indices)
                    if (index >= data.mVertices.size())
                        throw std::runtime_error("Triangle index out of range in " + node.mName);

                std::uint32_t uvSet = 0;
                const Nif::NiTexturingProperty::Texture* texture = nullptr;
                if (material.texturing && !material.texturing->mTextures.empty()
                    && material.texturing->mTextures[0].mEnabled)
                    texture = &material.texturing->mTextures[0];
                if (texture)
                {
                    if (texture->mSourceTexture.empty() || !texture->mSourceTexture->mExternal)
                        unsupported(node, "embedded or missing source texture");
                    const auto path = texturePath(texture->mSourceTexture->mFile, mVfs);
                    const auto [it, inserted] = mTextureIndices.emplace(std::string(path.value()), mModel.textures.size());
                    if (inserted)
                        mModel.textures.push_back(readTexture(path, mVfs));
                    mesh.texture = it->second;
                    uvSet = texture->mUVSet;
                    mesh.wrapS = texture->wrapS();
                    mesh.wrapT = texture->wrapT();
                    // Only base-level nearest/bilinear sampling is part of this milestone.
                    mesh.linear = texture->mFilter != 0;
                    if (texture->mFilter > 1)
                    {
                        const std::string warning = "Mipmap filter reduced to base-level linear sampling in the preview";
                        if (std::find(mModel.warnings.begin(), mModel.warnings.end(), warning) == mModel.warnings.end())
                            mModel.warnings.push_back(warning);
                    }
                    if (uvSet >= data.mUVList.size() || data.mUVList[uvSet].size() != data.mVertices.size())
                        throw std::runtime_error("Missing or incomplete UV set in " + node.mName);
                }
                if (!data.mColors.empty() && data.mColors.size() != data.mVertices.size())
                    throw std::runtime_error("Incomplete vertex colors in " + node.mName);
                mesh.vertices.reserve(data.mVertices.size());
                for (std::size_t i = 0; i < data.mVertices.size(); ++i)
                {
                    Vertex vertex;
                    const auto position = data.mVertices[i] * matrix;
                    const auto color = material.vertexColors && !data.mColors.empty()
                        ? data.mColors[i] : osg::Vec4f(1, 1, 1, 1);
                    for (int c = 0; c < 3; ++c)
                    {
                        if (!std::isfinite(position[c]))
                            throw std::runtime_error("Non-finite transformed vertex in " + node.mName);
                        vertex.position[c] = position[c];
                        mModel.minimum[c] = std::min(mModel.minimum[c], double(position[c]));
                        mModel.maximum[c] = std::max(mModel.maximum[c], double(position[c]));
                    }
                    for (int c = 0; c < 4; ++c)
                    {
                        vertex.color[c] = color[c] * material.color[c];
                        if (!std::isfinite(vertex.color[c]))
                            throw std::runtime_error("Non-finite material or vertex color in " + node.mName);
                    }
                    if (texture)
                        for (int c = 0; c < 2; ++c)
                        {
                            vertex.uv[c] = data.mUVList[uvSet][i][c];
                            if (!std::isfinite(vertex.uv[c]))
                                throw std::runtime_error("Non-finite UV in " + node.mName);
                        }
                    mesh.vertices.push_back(vertex);
                }
                mModel.meshes.push_back(std::move(mesh));
            }

        public:
            Loader(const VFS::Manager& vfs, Model& model) : mVfs(vfs), mModel(model) {}

            void visit(const Nif::NiAVObject& node, const osg::Matrixf& parent = osg::Matrixf::identity(),
                Material material = {}, unsigned depth = 0)
            {
                if (depth > 256 || !mAncestors.insert(&node).second)
                    throw std::runtime_error("Cyclic or excessively deep NIF node hierarchy");
                struct Guard
                {
                    std::set<const Nif::NiAVObject*>& ancestors;
                    const Nif::NiAVObject* node;
                    ~Guard() { ancestors.erase(node); }
                } guard{mAncestors, &node};
                bool hidden = node.isHidden() || node.mRecordType == Nif::RC_RootCollisionNode
                    || node.mRecordType == Nif::RC_AvoidNode;
                std::set<const Nif::Extra*> extras;
                for (auto extra = node.mExtra; !extra.empty(); extra = extra->mNext)
                {
                    if (!extras.insert(extra.getPtr()).second)
                        throw std::runtime_error("Cyclic NIF extra-data chain");
                    if (auto* text = dynamic_cast<const Nif::NiStringExtraData*>(extra.getPtr()))
                        hidden |= text->mData == "MRK";
                }
                if (hidden)
                {
                    ++mModel.hiddenNodes;
                    return;
                }
                if (!node.mController.empty())
                    unsupported(node, "animation controllers");
                properties(node, material);
                const auto matrix = node.mTransform.toMatrix() * parent;
                if (node.mRecordType == Nif::RC_NiTriShape || node.mRecordType == Nif::RC_NiTriStrips)
                    geometry(static_cast<const Nif::NiGeometry&>(node), matrix, material);
                else if (node.mRecordType == Nif::RC_NiNode)
                {
                    const auto& group = static_cast<const Nif::NiNode&>(node);
                    if (!group.mEffects.empty())
                        unsupported(node, "NIF dynamic effects");
                    for (const auto& child : group.mChildren)
                        if (!child.empty())
                            visit(*child.getPtr(), matrix, material, depth + 1);
                }
                else
                    unsupported(node, "only static NiNode / NiTriShape / NiTriStrips nodes are supported");
            }
        };
    }

    Model load(const std::vector<Source>& sources, const std::string& modelPath)
    {
        VFS::Manager vfs;
        for (const auto& source : sources)
        {
            if (source.archive)
            {
                if (Bsa::BSAFile::detectVersion(source.path) != Bsa::BsaVersion::Uncompressed)
                    throw std::runtime_error("Preview supports Morrowind BSA archives only: " + source.path.string());
                vfs.addArchive(std::make_unique<VFS::BsaArchive<Bsa::BSAFile>>(source.path, nullptr));
            }
            else
            {
                if (!std::filesystem::is_directory(source.path))
                    throw std::runtime_error("Data root is not a directory: " + source.path.string());
                vfs.addArchive(std::make_unique<VFS::FileSystemArchive>(source.path));
            }
        }
        vfs.buildIndex();
        const VFS::Path::Normalized path(modelPath);
        Nif::NIFFile nif(path);
        Nif::Reader reader(nif, nullptr);
        reader.parse(vfs.get(path));
        if (nif.mVersion != Nif::NIFFile::VER_MW)
            throw std::runtime_error("Preview supports Morrowind NIF version 4.0.0.2 only");
        Model model;
        model.path = path.value();
        model.source = vfs.getArchive(path);
        model.minimum.fill(std::numeric_limits<double>::infinity());
        model.maximum.fill(-std::numeric_limits<double>::infinity());
        model.textures.emplace_back(); // Explicit white texture for untextured geometry only.
        Loader loader(vfs, model);
        for (const auto* root : nif.mRoots)
        {
            const auto* node = dynamic_cast<const Nif::NiAVObject*>(root);
            if (!node)
                throw std::runtime_error("NIF root is missing or is not a scene node");
            loader.visit(*node);
        }
        if (model.meshes.empty())
            throw std::runtime_error("No supported visible triangles in the model");
        return model;
    }

    void inspect(const Model& model, std::ostream& out)
    {
        out << std::setprecision(17);
        std::size_t vertices = 0, triangles = 0;
        for (const auto& mesh : model.meshes)
        {
            vertices += mesh.vertices.size();
            triangles += mesh.indices.size() / 3;
        }
        out << "{\"renderer\":\"experimental-unlit-vulkan-preview\",\"model\":";
        jsonString(out, model.path);
        out << ",\"source\":";
        jsonString(out, model.source);
        out << ",\"meshes\":" << model.meshes.size() << ",\"vertices\":" << vertices
            << ",\"triangles\":" << triangles << ",\"hidden_nodes\":" << model.hiddenNodes << ",\"bounds\":[[";
        for (int i = 0; i < 3; ++i)
            out << (i ? "," : "") << model.minimum[i];
        out << "],[";
        for (int i = 0; i < 3; ++i)
            out << (i ? "," : "") << model.maximum[i];
        out << "]],\"textures\":[";
        for (std::size_t i = 1; i < model.textures.size(); ++i)
        {
            const auto& texture = model.textures[i];
            out << (i > 1 ? "," : "") << "{\"path\":";
            jsonString(out, texture.path);
            out << ",\"source\":";
            jsonString(out, texture.source);
            out << ",\"width\":" << texture.width << ",\"height\":" << texture.height << ",\"first_rgba\":[";
            for (int c = 0; c < 4; ++c)
                out << (c ? "," : "") << int(texture.rgba[c]);
            out << "]}";
        }
        out << "],\"warnings\":[";
        for (std::size_t i = 0; i < model.warnings.size(); ++i)
        {
            if (i)
                out << ',';
            jsonString(out, model.warnings[i]);
        }
        out << "]}\n";
    }
}
