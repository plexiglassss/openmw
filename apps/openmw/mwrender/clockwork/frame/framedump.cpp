#include "framedump.hpp"

#include "../../capture.hpp"

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/identity.hpp>
#include <components/diagnostics/json.hpp>
#include <components/diagnostics/tracevideo.hpp>
#include <components/diagnostics/watermark.hpp>
#include <components/files/conversion.hpp>

#include <osg/Image>
#include <osg/ref_ptr>

#include <algorithm>
#include <cstring>
#include <exception>
#include <format>
#include <fstream>
#include <utility>

namespace MWRender::Clockwork
{
    namespace
    {
        std::size_t writerCount()
        {
            const unsigned cores = std::max(2u, std::thread::hardware_concurrency());
            return std::clamp<std::size_t>(cores / 3, 2, 8);
        }
    }

    DumpClock::DumpClock(double rate)
        : mStep(rate > 0 ? 1 / rate : 0)
    {
    }

    bool DumpClock::due(double stamp)
    {
        if (mTaken > 0 && stamp < mNext)
            return false;
        if (mTaken == 0)
            mNext = stamp;
        ++mTaken;
        mNext += mStep;
        // A slow game takes every frame.
        if (mNext <= stamp)
            mNext = stamp + mStep;
        return true;
    }

    FrameDump::FrameDump(const FrameDumpRequest& request)
        : mRequest(request)
        , mExtension(request.mQuality > 0 ? "jpg" : "png")
        , mClock(request.mRate)
    {
        std::error_code error;
        std::filesystem::create_directories(mRequest.mDirectory, error);
        if (error)
            Log(Debug::Warning) << "Frame dump directory " << mRequest.mDirectory << ": " << error.message();
        const Diagnostics::Runtime& facts = Diagnostics::runtime();
        mLines[0] = Diagnostics::buildStamp();
        mLines[1] = facts.mRendererEntry + " "
            + (facts.mDeviceName.empty() ? facts.mGlRenderer : facts.mDeviceName + " " + facts.mDriver);
        const std::size_t writers = writerCount();
        mLimit = writers * 2 + 2;
        for (std::size_t index = 0; index < writers; ++index)
            mWriters.emplace_back([this] { run(); });
        Log(Debug::Info) << "Dumping frames to " << mRequest.mDirectory << " at " << mRequest.mRate << " a second";
    }

    FrameDump::~FrameDump()
    {
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            mStop = true;
        }
        mQueued.notify_all();
        for (std::thread& writer : mWriters)
            writer.join();
        const std::lock_guard<std::mutex> lock(mMutex);
        if (!mManifest)
            writeManifest();
    }

    unsigned FrameDump::taken() const
    {
        const std::lock_guard<std::mutex> lock(mMutex);
        return mIndex;
    }

    unsigned FrameDump::skipped() const
    {
        const std::lock_guard<std::mutex> lock(mMutex);
        return mSkipped;
    }

    void FrameDump::offer(
        const void* bytes, std::uint32_t width, std::uint32_t height, bool swap, unsigned frame, double stamp)
    {
        if (bytes == nullptr || width == 0 || height == 0 || mClosed.load(std::memory_order_relaxed))
            return;
        if (mStarted && mRequest.mSeconds > 0 && stamp - mFirst >= mRequest.mSeconds)
        {
            mClosed.store(true, std::memory_order_relaxed);
            const std::lock_guard<std::mutex> lock(mMutex);
            if (mQueue.empty() && mActive == 0 && !mManifest)
                writeManifest();
            return;
        }
        if (!mClock.due(stamp))
            return;
        if (!mStarted)
        {
            mStarted = true;
            mFirst = stamp;
        }

        Job job;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            // Queued and writing frames share the bound.
            if (mActive >= mLimit)
            {
                ++mSkipped;
                return;
            }
            if (!mFree.empty())
            {
                job.mBytes = std::move(mFree.back());
                mFree.pop_back();
            }
            job.mIndex = mIndex++;
            if (job.mIndex == 0)
                mFirstStamp = stamp;
            mLastStamp = stamp;
            mEngineFrames.push_back(frame);
            mWidth = width;
            mHeight = height;
            ++mActive;
        }
        job.mWidth = width;
        job.mHeight = height;
        job.mSwap = swap;
        job.mFrame = frame;
        job.mElapsed = stamp - mFirst;
        job.mBytes.resize(std::size_t{ width } * height * 4);
        std::memcpy(job.mBytes.data(), bytes, job.mBytes.size());
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            mQueue.push_back(std::move(job));
        }
        mQueued.notify_one();
    }

    void FrameDump::run()
    {
        while (true)
        {
            Job job;
            {
                std::unique_lock<std::mutex> lock(mMutex);
                mQueued.wait(lock, [this] { return mStop || !mQueue.empty(); });
                if (mQueue.empty())
                    return;
                job = std::move(mQueue.front());
                mQueue.pop_front();
            }
            bool written = false;
            try
            {
                write(job);
                written = true;
            }
            catch (const std::exception& error)
            {
                Log(Debug::Error) << "The frame dump lost frame " << job.mIndex << ": " << error.what();
            }
            {
                const std::lock_guard<std::mutex> lock(mMutex);
                --mActive;
                if (written)
                    ++mWritten;
                else
                    ++mSkipped;
                if (job.mBytes.capacity() > 0 && mFree.size() < mLimit)
                    mFree.push_back(std::move(job.mBytes));
                if (mClosed.load(std::memory_order_relaxed) && mQueue.empty() && mActive == 0 && !mManifest)
                    writeManifest();
            }
        }
    }

    void FrameDump::write(Job& job)
    {
        osg::ref_ptr<osg::Image> image = new osg::Image;
        Diagnostics::readbackToImage(job.mBytes.data(), job.mWidth, job.mHeight, job.mSwap, *image);
        if (mRequest.mWatermark)
        {
            std::array<std::string, 3> lines = mLines;
            lines[2] = std::format("dump f{} {:.3f}s", job.mFrame, job.mElapsed);
            const Diagnostics::WatermarkRect rect
                = Diagnostics::drawWatermark(image->data(), image->s(), image->t(), 3, lines);
            const std::lock_guard<std::mutex> lock(mMutex);
            mMarkX = rect.mX;
            mMarkY = rect.mY;
            mMarkWidth = rect.mWidth;
            mMarkHeight = rect.mHeight;
        }
        image->dirty();
        const std::string encoded = encodeImage(*image, mExtension, mRequest.mQuality);
        const std::filesystem::path path = mRequest.mDirectory / std::format("{:06}.{}", job.mIndex, mExtension);
        std::ofstream stream(path, std::ios::binary);
        stream.write(encoded.data(), static_cast<std::streamsize>(encoded.size()));
        if (!stream)
            throw std::runtime_error("Failed to write " + Files::pathToUnicodeString(path));
    }

    void FrameDump::writeManifest()
    {
        mManifest = true;
        // A destructor calls this, so nothing may escape.
        try
        {
            Diagnostics::Json json;
            json.beginObject();
            json.key("width").value(static_cast<double>(mWidth));
            json.key("height").value(static_cast<double>(mHeight));
            const double seconds = mIndex > 1 ? mLastStamp - mFirstStamp : 0;
            json.key("rate_requested").value(mRequest.mRate);
            json.key("rate_achieved").value(seconds > 0 ? (mIndex - 1) / seconds : 0);
            json.key("seconds").value(seconds);
            json.key("frames").value(static_cast<double>(mIndex));
            json.key("written").value(static_cast<double>(mWritten));
            json.key("skipped").value(static_cast<double>(mSkipped));
            json.key("first_frame").value(mEngineFrames.empty() ? 0 : static_cast<double>(mEngineFrames.front()));
            json.key("last_frame").value(mEngineFrames.empty() ? 0 : static_cast<double>(mEngineFrames.back()));
            json.pair("format", mExtension);
            json.key("quality").value(static_cast<double>(mRequest.mQuality));
            json.key("watermark").beginObject();
            json.key("x").value(static_cast<double>(mMarkX));
            json.key("y").value(static_cast<double>(mMarkY));
            json.key("width").value(static_cast<double>(mMarkWidth));
            json.key("height").value(static_cast<double>(mMarkHeight));
            json.endObject();
            // The engine frame of each image.
            json.key("engine_frames").beginArray();
            for (const unsigned frame : mEngineFrames)
                json.value(static_cast<double>(frame));
            json.endArray();
            json.key("build").raw(Diagnostics::buildIdentity());
            json.key("renderer").raw(Diagnostics::rendererIdentity());
            json.pair("device", Diagnostics::runtime().mDeviceName);
            json.key("host").raw(Diagnostics::hostIdentity());
            json.endObject();
            const std::filesystem::path path = mRequest.mDirectory / "frames.json";
            std::ofstream stream(path, std::ios::binary);
            stream << json.text() << "\n";
            if (!stream)
                Log(Debug::Warning) << "Failed to write " << path;
        }
        catch (const std::exception& error)
        {
            Log(Debug::Warning) << "Failed to write the frame manifest: " << error.what();
        }
    }
}
