#include "capturewriter.hpp"

#include "json.hpp"

#include <components/debug/debuglog.hpp>
#include <components/files/conversion.hpp>

#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <exception>
#include <fstream>
#include <iterator>
#include <map>
#include <numeric>
#include <stdexcept>

namespace Diagnostics
{
    namespace
    {
        void putLittle(std::string& out, std::uint32_t value, int bytes)
        {
            for (int i = 0; i < bytes; ++i)
                out.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
        }

        std::string deflateBytes(const std::string& input)
        {
            z_stream stream{};
            if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK)
                throw std::runtime_error("Failed to start deflate");
            std::string out;
            out.resize(deflateBound(&stream, static_cast<uLong>(input.size())));
            stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
            stream.avail_in = static_cast<uInt>(input.size());
            stream.next_out = reinterpret_cast<Bytef*>(out.data());
            stream.avail_out = static_cast<uInt>(out.size());
            const int result = deflate(&stream, Z_FINISH);
            const std::size_t written = out.size() - stream.avail_out;
            deflateEnd(&stream);
            if (result != Z_STREAM_END)
                throw std::runtime_error("Failed to deflate a capture section");
            out.resize(written);
            return out;
        }

        std::pair<std::uint32_t, std::uint32_t> dosTimestamp()
        {
            const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
            std::tm local{};
#ifdef _WIN32
            localtime_s(&local, &now);
#else
            localtime_r(&now, &local);
#endif
            const std::uint32_t time = static_cast<std::uint32_t>(
                (local.tm_hour << 11) | (local.tm_min << 5) | (std::max(0, local.tm_sec) / 2));
            const std::uint32_t date = static_cast<std::uint32_t>(
                ((std::max(0, local.tm_year - 80)) << 9) | ((local.tm_mon + 1) << 5) | std::max(1, local.tm_mday));
            return { time, date };
        }

        /// One zip entry, deflated once.
        struct StoredFile
        {
            std::string mName;
            std::string mData;
            std::uint32_t mCrc = 0;
            std::size_t mSize = 0;
        };

        StoredFile storeFile(std::string name, const std::string& content)
        {
            StoredFile file;
            file.mName = std::move(name);
            file.mData = deflateBytes(content);
            file.mCrc = static_cast<std::uint32_t>(
                crc32(0, reinterpret_cast<const Bytef*>(content.data()), static_cast<uInt>(content.size())));
            file.mSize = content.size();
            return file;
        }

        std::size_t storedSize(const std::vector<StoredFile>& files)
        {
            return std::accumulate(files.begin(), files.end(), std::size_t{ 0 },
                [](std::size_t sum, const StoredFile& file) { return sum + file.mData.size(); });
        }

        std::size_t rawSize(const std::vector<std::string>& payloads)
        {
            return std::accumulate(payloads.begin(), payloads.end(), std::size_t{ 0 },
                [](std::size_t sum, const std::string& payload) { return sum + payload.size(); });
        }

        // Packs deflated entries into a zip.
        std::string packZip(const std::vector<const StoredFile*>& files)
        {
            const auto [dosTime, dosDate] = dosTimestamp();
            std::string body;
            std::string central;
            std::uint32_t entries = 0;
            for (const StoredFile* const file : files)
            {
                const std::uint32_t offset = static_cast<std::uint32_t>(body.size());
                const std::string& name = file->mName;

                putLittle(body, 0x04034b50, 4);
                putLittle(body, 20, 2);
                putLittle(body, 0, 2);
                putLittle(body, 8, 2);
                putLittle(body, dosTime, 2);
                putLittle(body, dosDate, 2);
                putLittle(body, file->mCrc, 4);
                putLittle(body, static_cast<std::uint32_t>(file->mData.size()), 4);
                putLittle(body, static_cast<std::uint32_t>(file->mSize), 4);
                putLittle(body, static_cast<std::uint32_t>(name.size()), 2);
                putLittle(body, 0, 2);
                body += name;
                body += file->mData;

                putLittle(central, 0x02014b50, 4);
                putLittle(central, 20, 2);
                putLittle(central, 20, 2);
                putLittle(central, 0, 2);
                putLittle(central, 8, 2);
                putLittle(central, dosTime, 2);
                putLittle(central, dosDate, 2);
                putLittle(central, file->mCrc, 4);
                putLittle(central, static_cast<std::uint32_t>(file->mData.size()), 4);
                putLittle(central, static_cast<std::uint32_t>(file->mSize), 4);
                putLittle(central, static_cast<std::uint32_t>(name.size()), 2);
                putLittle(central, 0, 2);
                putLittle(central, 0, 2);
                putLittle(central, 0, 2);
                putLittle(central, 0, 2);
                putLittle(central, 0, 4);
                putLittle(central, offset, 4);
                central += name;
                ++entries;
            }

            const std::uint32_t centralOffset = static_cast<std::uint32_t>(body.size());
            body += central;
            putLittle(body, 0x06054b50, 4);
            putLittle(body, 0, 2);
            putLittle(body, 0, 2);
            putLittle(body, entries, 2);
            putLittle(body, entries, 2);
            putLittle(body, static_cast<std::uint32_t>(central.size()), 4);
            putLittle(body, centralOffset, 4);
            putLittle(body, 0, 2);
            return body;
        }
    }

    std::string captureFileName(const std::string& id, const std::string& wallTimeUtc)
    {
        std::string stamp;
        for (const char c : wallTimeUtc)
        {
            if (c == 'T')
                stamp.push_back('-');
            else if (std::isdigit(static_cast<unsigned char>(c)))
                stamp.push_back(c);
            if (stamp.size() == 15)
                break;
        }
        return "clockwork-" + stamp + "-" + id + ".omwcap";
    }

    std::size_t deflatedSize(const std::string& text)
    {
        return deflateBytes(text).size();
    }

    std::optional<std::string> readCaptureEntry(const std::filesystem::path& capture, std::string_view name)
    {
        std::ifstream stream(capture, std::ios::binary);
        const std::string zip((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
        const auto little = [&](std::size_t at, int bytes) {
            std::uint32_t value = 0;
            for (int i = 0; i < bytes && at + i < zip.size(); ++i)
                value |= static_cast<std::uint32_t>(static_cast<unsigned char>(zip[at + i])) << (8 * i);
            return value;
        };
        // Without a zip comment, the end record ends the file.
        if (zip.size() < 22 || little(zip.size() - 22, 4) != 0x06054b50)
            throw std::runtime_error("Not a capture: " + Files::pathToUnicodeString(capture));
        const std::uint32_t entries = little(zip.size() - 12, 2);
        std::size_t at = little(zip.size() - 6, 4);
        for (std::uint32_t entry = 0; entry < entries && at + 46 <= zip.size(); ++entry)
        {
            const std::uint32_t method = little(at + 10, 2);
            const std::uint32_t stored = little(at + 20, 4);
            const std::uint32_t size = little(at + 24, 4);
            const std::uint32_t nameBytes = little(at + 28, 2);
            const std::uint32_t local = little(at + 42, 4);
            const std::string_view found = std::string_view(zip).substr(at + 46, nameBytes);
            at += 46 + nameBytes + little(at + 30, 2) + little(at + 32, 2);
            if (found != name)
                continue;
            const std::size_t data = local + 30 + little(local + 26, 2) + little(local + 28, 2);
            if (data + stored > zip.size())
                throw std::runtime_error("Cut capture entry: " + std::string(name));
            if (method == 0)
                return zip.substr(data, stored);
            std::string out(size, '\0');
            z_stream inflater{};
            if (inflateInit2(&inflater, -MAX_WBITS) != Z_OK)
                throw std::runtime_error("Failed to start inflate");
            inflater.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(zip.data() + data));
            inflater.avail_in = stored;
            inflater.next_out = reinterpret_cast<Bytef*>(out.data());
            inflater.avail_out = size;
            const int result = inflate(&inflater, Z_FINISH);
            inflateEnd(&inflater);
            if (result != Z_STREAM_END)
                throw std::runtime_error("Corrupt capture entry: " + std::string(name));
            return out;
        }
        return std::nullopt;
    }

    std::string_view priorityName(Priority priority)
    {
        switch (priority)
        {
            case Priority::P0:
                return "P0";
            case Priority::P1:
                return "P1";
            case Priority::P2:
                return "P2";
        }
        return "P1";
    }

    std::string_view captureStateName(CaptureState state)
    {
        switch (state)
        {
            case CaptureState::Pending:
                return "pending";
            case CaptureState::Writing:
                return "writing";
            case CaptureState::Complete:
                return "complete";
            case CaptureState::Partial:
                return "partial";
            case CaptureState::Failed:
                return "failed";
        }
        return "pending";
    }

    CaptureWriter::CaptureWriter()
        : mThread([this] { run(); })
    {
    }

    CaptureWriter::~CaptureWriter()
    {
        {
            const std::lock_guard lock(mMutex);
            mStop = true;
        }
        mCondition.notify_all();
        mThread.join();
    }

    bool CaptureWriter::idle() const
    {
        const std::lock_guard lock(mMutex);
        return mQueue.empty() && !mBusy;
    }

    CaptureStatus CaptureWriter::status(const std::string& id) const
    {
        const std::lock_guard lock(mMutex);
        const auto found = mStatus.find(id);
        if (found == mStatus.end())
            return CaptureStatus{};
        return found->second;
    }

    void CaptureWriter::fail(const std::string& id)
    {
        CaptureStatus status;
        status.mState = CaptureState::Failed;
        setStatus(id, status);
    }

    void CaptureWriter::setStatus(const std::string& id, const CaptureStatus& status)
    {
        const std::lock_guard lock(mMutex);
        mStatus[id] = status;
    }

    void CaptureWriter::submit(const std::filesystem::path& directory, const Manifest& manifest,
        std::vector<Section> sections, const Budget& budget, Prepare prepare)
    {
        Bundle bundle;
        bundle.mPath = directory / Files::pathFromUnicodeString(captureFileName(manifest.mId, manifest.mWallTimeUtc));
        bundle.mManifest = manifest;
        bundle.mBudget = budget;
        bundle.mSections = std::move(sections);
        bundle.mPrepare = std::move(prepare);

        CaptureStatus status;
        status.mState = CaptureState::Writing;
        status.mPath = Files::pathToUnicodeString(bundle.mPath);
        status.mRows = manifest.mRows;
        setStatus(manifest.mId, status);
        {
            const std::lock_guard lock(mMutex);
            mQueue.push_back(std::move(bundle));
        }
        mCondition.notify_one();
    }

    void CaptureWriter::serialize(Bundle& bundle)
    {
        std::vector<Section>& sections = bundle.mSections;
        if (bundle.mPrepare)
        {
            try
            {
                bundle.mPrepare(bundle.mManifest, sections);
            }
            catch (const std::exception& e)
            {
                bundle.mErrors.push_back(std::string("prepare: ") + e.what());
            }
            bundle.mPrepare = nullptr;
        }
        bundle.mMeasures = bundle.mManifest.mMeasures;
        bundle.mDropped.assign(sections.size(), false);

        std::size_t estimate = 0;
        for (const Section& section : sections)
            if (section.mAbsent.empty())
                estimate += section.mEstimate;
        if (estimate > bundle.mBudget.mTarget)
        {
            for (std::size_t i = 0; i < sections.size(); ++i)
            {
                if (sections[i].mPriority != Priority::P2 || !sections[i].mAbsent.empty())
                    continue;
                bundle.mDropped[i] = true;
                bundle.mMeasures.push_back("dropped " + sections[i].mName + ": estimate over target");
            }
        }

        bundle.mPayloads.resize(sections.size());
        for (std::size_t i = 0; i < sections.size(); ++i)
        {
            if (bundle.mDropped[i] || !sections[i].mAbsent.empty())
                continue;
            for (SectionEntry& entry : sections[i].mEntries)
            {
                try
                {
                    bundle.mPayloads[i].push_back(entry.mSerialize());
                }
                catch (const std::exception& e)
                {
                    bundle.mPayloads[i].emplace_back();
                    bundle.mErrors.push_back(sections[i].mName + ": " + e.what());
                }
                // Serializers may hold a second copy.
                entry.mSerialize = nullptr;
            }
        }
    }

    void CaptureWriter::write(Bundle& bundle)
    {
        serialize(bundle);
        const std::vector<Section>& sections = bundle.mSections;
        std::vector<bool>& dropped = bundle.mDropped;
        std::vector<std::string>& measures = bundle.mMeasures;

        std::vector<std::vector<StoredFile>> stored(sections.size());
        for (std::size_t i = 0; i < sections.size(); ++i)
        {
            if (dropped[i] || !sections[i].mAbsent.empty())
                continue;
            stored[i].reserve(sections[i].mEntries.size());
            for (std::size_t entry = 0; entry < sections[i].mEntries.size(); ++entry)
                stored[i].push_back(storeFile(sections[i].mEntries[entry].mPath, bundle.mPayloads[i][entry]));
        }
        const auto total = [&] {
            std::size_t sum = 0;
            for (std::size_t i = 0; i < sections.size(); ++i)
                if (!dropped[i])
                    sum += storedSize(stored[i]);
            return sum;
        };

        if (total() > bundle.mBudget.mHardCap)
        {
            std::vector<std::size_t> largestFirst;
            for (std::size_t i = 0; i < sections.size(); ++i)
                if (!dropped[i] && sections[i].mPriority == Priority::P1)
                    largestFirst.push_back(i);
            std::sort(largestFirst.begin(), largestFirst.end(),
                [&](std::size_t a, std::size_t b) { return storedSize(stored[a]) > storedSize(stored[b]); });
            for (const std::size_t i : largestFirst)
            {
                if (total() <= bundle.mBudget.mHardCap)
                    break;
                dropped[i] = true;
                measures.push_back("dropped " + sections[i].mName + ": over the hard cap");
            }
        }

        const Manifest& manifest = bundle.mManifest;
        const std::vector<std::string>& errors = bundle.mErrors;
        Json json;
        json.beginObject();
        json.pair("protocol", "omwcap-1");
        json.pair("id", manifest.mId);
        json.pair("kind", manifest.mKind);
        json.pair("status", errors.empty() ? "complete" : "partial");
        json.key("frame").value(static_cast<double>(manifest.mFrame));
        json.key("viewer_frame").value(static_cast<double>(manifest.mViewerFrame));
        json.key("rows").value(static_cast<double>(manifest.mRows));
        json.pair("wall_time_utc", manifest.mWallTimeUtc);
        json.pair("note", manifest.mNote);
        json.pair("quality", manifest.mQuality);
        json.key("build").raw(manifest.mBuild.empty() ? "{}" : manifest.mBuild);
        json.key("renderer").raw(manifest.mRenderer.empty() ? "{}" : manifest.mRenderer);
        json.pair("device", manifest.mDevice);
        json.pair("image", manifest.mImage);
        if (!manifest.mGuiImage.empty())
            json.pair("gui_image", manifest.mGuiImage);
        json.key("watermark").beginObject();
        json.key("x").value(static_cast<double>(manifest.mWatermarkX));
        json.key("y").value(static_cast<double>(manifest.mWatermarkY));
        json.key("w").value(static_cast<double>(manifest.mWatermarkWidth));
        json.key("h").value(static_cast<double>(manifest.mWatermarkHeight));
        json.key("lines").beginArray();
        for (const std::string& line : manifest.mWatermarkLines)
            json.value(line);
        json.endArray().endObject();
        json.key("budget").beginObject();
        json.pair("measure", "deflated bytes");
        json.key("target").value(static_cast<double>(bundle.mBudget.mTarget));
        json.key("hard_cap").value(static_cast<double>(bundle.mBudget.mHardCap));
        json.endObject();
        json.key("sections").beginObject();
        for (std::size_t i = 0; i < sections.size(); ++i)
        {
            json.key(sections[i].mName).beginObject();
            json.pair("letter", sections[i].mLetter);
            json.pair("priority", priorityName(sections[i].mPriority));
            if (!sections[i].mAbsent.empty())
            {
                json.pair("state", "absent");
                json.pair("reason", sections[i].mAbsent);
            }
            else
            {
                json.pair("state", dropped[i] ? "dropped" : "present");
                json.key("estimate").value(static_cast<double>(sections[i].mEstimate));
                json.key("bytes").value(static_cast<double>(dropped[i] ? 0 : rawSize(bundle.mPayloads[i])));
                json.key("deflated").value(static_cast<double>(dropped[i] ? 0 : storedSize(stored[i])));
                json.key("dropped").value(dropped[i]);
                // Tools read the key; sections never downsample.
                json.key("downsampled").value(false);
                json.key("files").beginArray();
                if (!dropped[i])
                    for (const SectionEntry& entry : sections[i].mEntries)
                        json.value(entry.mPath);
                json.endArray();
            }
            json.endObject();
        }
        json.endObject();
        json.key("measures").beginArray();
        for (const std::string& measure : measures)
            json.value(measure);
        json.endArray();
        json.key("errors").beginArray();
        for (const std::string& error : errors)
            json.value(error);
        json.endArray();
        json.endObject();

        const StoredFile manifestFile = storeFile("manifest.json", json.text());
        std::vector<const StoredFile*> files{ &manifestFile };
        for (std::size_t i = 0; i < sections.size(); ++i)
            if (!dropped[i])
                for (const StoredFile& file : stored[i])
                    files.push_back(&file);

        CaptureStatus status = this->status(manifest.mId);
        status.mDropped = 0;
        status.mSections.clear();
        for (std::size_t i = 0; i < sections.size(); ++i)
        {
            status.mDropped += dropped[i] ? 1 : 0;
            if (!dropped[i] && sections[i].mAbsent.empty())
                status.mSections.push_back(sections[i].mName);
        }

        std::filesystem::path temporary = bundle.mPath;
        temporary += ".part";
        const std::string zip = packZip(files);
        {
            std::ofstream stream(temporary, std::ios::binary);
            stream.write(zip.data(), static_cast<std::streamsize>(zip.size()));
            if (!stream)
                throw std::runtime_error("Failed to write the capture file");
        }
        std::filesystem::rename(temporary, bundle.mPath);
        status.mBytes = zip.size();
        status.mState = errors.empty() ? CaptureState::Complete : CaptureState::Partial;
        setStatus(manifest.mId, status);
        Log(Debug::Info) << "Capture written to " << bundle.mPath << " (" << zip.size() << " bytes)";
    }

    void CaptureWriter::run()
    {
        while (true)
        {
            Bundle bundle;
            {
                std::unique_lock lock(mMutex);
                mCondition.wait(lock, [this] { return mStop || !mQueue.empty(); });
                if (mQueue.empty())
                    return;
                bundle = std::move(mQueue.front());
                mQueue.pop_front();
                mBusy = true;
            }

            try
            {
                write(bundle);
            }
            catch (const std::exception& e)
            {
                CaptureStatus current = status(bundle.mManifest.mId);
                current.mState = CaptureState::Failed;
                setStatus(bundle.mManifest.mId, current);
                Log(Debug::Error) << "Failed to write capture " << bundle.mManifest.mId << ": " << e.what();
            }

            {
                const std::lock_guard lock(mMutex);
                mBusy = false;
            }
        }
    }
}
