// Portions of this implementation are derived from acquire-zarr 0.8.1
// This file was modified for ScopeWriter's filesystem-only OME-Zarr backend

#include "PixelTypes.h"
#include "ZarrWriter.h"
#include "zarr/Chunk.h"
#include "zarr/Downsample.h"
#include "zarr/FileHandle.h"
#include "zarr/FrameQueue.h"
#include "zarr/Shard.h"
#include "zarr/ThreadPool.h"

#include <algorithm>
#include <cstring>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace scopewriter::internal
{
    namespace
    {
        int chunkWidth(const WriterSettings& settings)
        {
            return (std::min)(settings.width, settings.zarrChunkWidth);
        }

        int chunkHeight(const WriterSettings& settings)
        {
            return (std::min)(settings.height, settings.zarrChunkHeight);
        }

        int chunkCount(int extent, int chunkExtent)
        {
            return (extent + chunkExtent - 1) / chunkExtent;
        }

        // Geometry of every resolution level, from the full resolution down. Each
        // level halves X and Y, rounding up, and stops at a single pixel.
        std::vector<WriterSettings> pyramidLevels(const WriterSettings& settings)
        {
            constexpr std::size_t maxLevels = 16;
            std::vector<WriterSettings> levels{settings};
            const auto wantsAnotherLevel = [&settings, &levels]()
            {
                const WriterSettings& last = levels.back();
                if (last.width == 1 && last.height == 1)
                {
                    return false;
                }
                return settings.zarrPyramidLevels == 0
                    ? last.width > settings.zarrChunkWidth || last.height > settings.zarrChunkHeight
                    : levels.size() < static_cast<std::size_t>(settings.zarrPyramidLevels);
            };
            while (levels.size() < maxLevels && wantsAnotherLevel())
            {
                WriterSettings next = levels.back();
                next.width = (next.width + 1) / 2;
                next.height = (next.height + 1) / 2;
                levels.push_back(std::move(next));
            }
            return levels;
        }

        std::string imageName(const WriterSettings& settings, int positionIndex)
        {
            if (settings.positionCount == 1)
            {
                return settings.imageName;
            }
            const PositionMetadata* position = settings.positions.empty()
                ? nullptr
                : &settings.positions[static_cast<std::size_t>(positionIndex)];
            return settings.imageName + ' '
                + (position != nullptr && !position->name.empty()
                       ? position->name
                       : "Position " + std::to_string(positionIndex + 1));
        }

        int shardChunkCount(int totalChunks, int configuredChunks)
        {
            return configuredChunks > 0
                ? (std::min)(totalChunks, configuredChunks)
                : totalChunks;
        }

        std::string jsonEscape(const std::string& value)
        {
            std::ostringstream output;
            output << '"';
            for (const unsigned char character : value)
            {
                switch (character)
                {
                case '"': output << "\\\""; break;
                case '\\': output << "\\\\"; break;
                case '\b': output << "\\b"; break;
                case '\f': output << "\\f"; break;
                case '\n': output << "\\n"; break;
                case '\r': output << "\\r"; break;
                case '\t': output << "\\t"; break;
                default:
                    if (character < 0x20)
                    {
                        output << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                               << static_cast<int>(character) << std::dec;
                    }
                    else
                    {
                        output << static_cast<char>(character);
                    }
                    break;
                }
            }
            output << '"';
            return output.str();
        }

        std::string number(double value)
        {
            std::ostringstream output;
            output << std::setprecision(17) << value;
            return output.str();
        }

        std::string rgbHex(std::uint32_t color)
        {
            std::ostringstream output;
            output << std::uppercase << std::hex << std::setw(6) << std::setfill('0')
                   << (color & 0x00ffffffu);
            return output.str();
        }

        // Replace one metadata file atomically
        bool writeFileAtomically(const std::filesystem::path& path,
                                 const void* data,
                                 std::size_t byteCount,
                                 std::string& error)
        {
            std::error_code filesystemError;
            std::filesystem::create_directories(path.parent_path(), filesystemError);
            if (filesystemError)
            {
                error = "Failed to create OME-Zarr directory: " + filesystemError.message();
                return false;
            }
            std::filesystem::path temporary = path;
            temporary += ".scopewriter.tmp";
            std::filesystem::remove(temporary, filesystemError);
            filesystemError.clear();
            std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
            if (!output)
            {
                error = "Failed to open temporary OME-Zarr metadata";
                return false;
            }
            output.write(static_cast<const char*>(data), static_cast<std::streamsize>(byteCount));
            output.close();
            if (!output)
            {
                std::filesystem::remove(temporary, filesystemError);
                error = "Failed to write temporary OME-Zarr metadata";
                return false;
            }
#if defined(_WIN32)
            if (!MoveFileExW(temporary.c_str(),
                             path.c_str(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            {
                std::filesystem::remove(temporary, filesystemError);
                error = "Failed to replace OME-Zarr metadata";
                return false;
            }
#else
            std::filesystem::rename(temporary, path, filesystemError);
            if (filesystemError)
            {
                std::filesystem::remove(temporary, filesystemError);
                error = "Failed to replace OME-Zarr metadata";
                return false;
            }
#endif
            return true;
        }

        bool writeTextFile(const std::filesystem::path& path,
                           const std::string& text,
                           std::string& error)
        {
            return writeFileAtomically(path, text.data(), text.size(), error);
        }

        // Build multiscale group metadata
        std::string groupMetadata(const WriterSettings& settings,
                                  const std::string& customMetadata,
                                  int positionIndex)
        {
            std::ostringstream json;
            json << "{\n"
                 << "  \"zarr_format\": 3,\n"
                 << "  \"consolidated_metadata\": null,\n"
                 << "  \"node_type\": \"group\",\n"
                 << "  \"attributes\": {\n"
                 << "    \"scopewriter\": " << customMetadata << ",\n"
                 << "    \"ome\": {\n"
                 << "      \"version\": \"0.5\",\n"
                 << "      \"multiscales\": [{\n"
                 << "        \"name\": " << jsonEscape(imageName(settings, positionIndex)) << ",\n"
                 << "        \"axes\": [";

            const auto axis = [&json](const char* name, const char* type, const char* unit)
            {
                json << "{\"name\":" << jsonEscape(name)
                     << ",\"type\":" << jsonEscape(type);
                if (unit != nullptr)
                {
                    json << ",\"unit\":" << jsonEscape(unit);
                }
                json << '}';
            };
            axis("t", "time", settings.timeIncrementMs > 0.0 ? "millisecond" : nullptr);
            json << ',';
            axis("c", "channel", nullptr);
            json << ',';
            axis("z", "space", settings.physicalSizeZUm > 0.0 ? "micrometer" : nullptr);
            json << ',';
            axis("y", "space", settings.physicalSizeYUm > 0.0 ? "micrometer" : nullptr);
            json << ',';
            axis("x", "space", settings.physicalSizeXUm > 0.0 ? "micrometer" : nullptr);

            const std::size_t levelCount = pyramidLevels(settings).size();
            json << "],\n";
            if (levelCount > 1)
            {
                json << "        \"type\": \"mean\",\n";
            }
            json << "        \"datasets\": [";
            for (std::size_t level = 0; level < levelCount; ++level)
            {
                // Each level is twice as coarse as the one before it in X and Y. Without a
                // physical size the scale is the factor to the first level.
                const double factor = static_cast<double>(std::uint64_t{1} << level);
                if (level != 0)
                    json << ',';
                json << "{\"path\":\"" << level << "\","
                     << "\"coordinateTransformations\":[{\"type\":\"scale\",\"scale\":["
                     << (settings.timeIncrementMs > 0.0 ? number(settings.timeIncrementMs) : "1")
                     << ",1,"
                     << (settings.physicalSizeZUm > 0.0 ? number(settings.physicalSizeZUm) : "1")
                     << ','
                     << number((settings.physicalSizeYUm > 0.0 ? settings.physicalSizeYUm : 1.0)
                               * factor)
                     << ','
                     << number((settings.physicalSizeXUm > 0.0 ? settings.physicalSizeXUm : 1.0)
                               * factor)
                     << "]}";
                if (!settings.positions.empty())
                {
                    const auto& position = settings.positions[static_cast<std::size_t>(positionIndex)];
                    // The stage position places the image in space, in the unit of the axes.
                    // An axis without a physical size has no unit to place it in.
                    const bool placeX = position.xUm && settings.physicalSizeXUm > 0.0;
                    const bool placeY = position.yUm && settings.physicalSizeYUm > 0.0;
                    const bool placeZ = position.zUm && settings.physicalSizeZUm > 0.0;
                    if (placeX || placeY || placeZ)
                    {
                        json << ",{" << "\"type\":\"translation\",\"translation\":[0,0,"
                             << (placeZ ? number(*position.zUm) : "0") << ','
                             << (placeY ? number(*position.yUm) : "0") << ','
                             << (placeX ? number(*position.xUm) : "0") << "]}";
                    }
                }
                json << "]}";
            }
            json << "]}],\n"
                 << "      \"omero\": {\"channels\":[";
            // The display window spans the integer range of the significant bits.
            // Floating point data has no fixed range, so it carries no window.
            const PixelTypeInfo& pixelInfo = pixelTypeInfo(settings.pixelType);
            std::string window;
            if (pixelInfo.kind == SampleKind::Unsigned)
            {
                const std::string end = std::to_string(
                    (std::uint64_t{1} << settings.significantBits) - 1);
                window = "{\"start\":0,\"end\":" + end + ",\"min\":0,\"max\":" + end + "}";
            }
            else if (pixelInfo.kind == SampleKind::Signed)
            {
                const std::int64_t high = (std::int64_t{1} << (settings.significantBits - 1)) - 1;
                const std::string start = std::to_string(-high - 1);
                const std::string end = std::to_string(high);
                window = "{\"start\":" + start + ",\"end\":" + end
                    + ",\"min\":" + start + ",\"max\":" + end + "}";
            }
            for (int channelIndex = 0; channelIndex < settings.channelCount; ++channelIndex)
            {
                if (channelIndex != 0)
                    json << ',';
                const ChannelMetadata* channel = settings.channels.empty()
                    ? nullptr
                    : &settings.channels[static_cast<std::size_t>(channelIndex)];
                const std::string label = channel != nullptr && !channel->name.empty()
                    ? channel->name
                    : "Channel " + std::to_string(channelIndex + 1);
                json << "{\"label\":" << jsonEscape(label)
                     << ",\"color\":" << jsonEscape(channel != nullptr && channel->colorRGB
                                                           ? rgbHex(*channel->colorRGB)
                                                           : "FFFFFF");
                if (!window.empty())
                {
                    json << ",\"window\":" << window;
                }
                json << '}';
            }
            json << "]}\n"
                 << "    }\n"
                 << "  }\n"
                 << "}\n";
            return json.str();
        }

        std::string rootGroupMetadata()
        {
            return "{\n"
                   "  \"zarr_format\": 3,\n"
                   "  \"node_type\": \"group\",\n"
                   "  \"attributes\": {\"ome\":{\"version\":\"0.5\","
                   "\"bioformats2raw.layout\":3}}\n"
                   "}\n";
        }

        std::string seriesGroupMetadata(const std::vector<std::string>& seriesNames)
        {
            std::ostringstream json;
            json << "{\n"
                 << "  \"zarr_format\": 3,\n"
                 << "  \"node_type\": \"group\",\n"
                 << "  \"attributes\": {\"ome\":{\"version\":\"0.5\",\"series\":[";
            for (std::size_t index = 0; index < seriesNames.size(); ++index)
            {
                if (index != 0)
                    json << ',';
                json << jsonEscape(seriesNames[index]);
            }
            json << "]}}\n}\n";
            return json.str();
        }

        // Build Zarr array metadata for the current shape
        std::string arrayMetadata(const WriterSettings& settings, std::int64_t sizeT)
        {
            const int chunkWidthValue = chunkWidth(settings);
            const int chunkHeightValue = chunkHeight(settings);
            const int chunksX = chunkCount(settings.width, chunkWidthValue);
            const int chunksY = chunkCount(settings.height, chunkHeightValue);
            const int shardChunksX = shardChunkCount(chunksX,
                                                     settings.zarrShardWidthChunks);
            const int shardChunksY = shardChunkCount(chunksY,
                                                     settings.zarrShardHeightChunks);
            const char* dataType = pixelTypeInfo(settings.pixelType).zarr;

            std::ostringstream json;
            json << "{\n"
                 << "  \"shape\": [" << sizeT << ',' << settings.channelCount << ','
                 << settings.zCount << ','
                 << settings.height << ',' << settings.width << "],\n"
                 << "  \"chunk_grid\": {\"name\":\"regular\",\"configuration\":{"
                 << "\"chunk_shape\":[1,1,1," << shardChunksY * chunkHeightValue << ','
                 << shardChunksX * chunkWidthValue << "]}},\n"
                 << "  \"chunk_key_encoding\": {\"name\":\"default\","
                 << "\"configuration\":{\"separator\":\"/\"}},\n"
                 << "  \"fill_value\": 0,\n"
                 << "  \"attributes\": {},\n"
                 << "  \"zarr_format\": 3,\n"
                 << "  \"node_type\": \"array\",\n"
                 << "  \"storage_transformers\": [],\n"
                 << "  \"data_type\": " << jsonEscape(dataType) << ",\n"
                 << "  \"dimension_names\": [\"t\",\"c\",\"z\",\"y\",\"x\"],\n"
                 << "  \"codecs\": [{\"name\":\"sharding_indexed\",\"configuration\":{"
                 << "\"chunk_shape\":[1,1,1," << chunkHeightValue << ','
                 << chunkWidthValue << "],"
                 << "\"index_codecs\":[{\"name\":\"bytes\",\"configuration\":{"
                 << "\"endian\":\"little\"}},{\"name\":\"crc32c\"}],"
                 << "\"index_location\":\"end\",\"codecs\":[{\"name\":\"bytes\","
                 << "\"configuration\":{\"endian\":\"little\"}}";
            if (settings.enableCompression)
            {
                json << ",{\"name\":\"zstd\",\"configuration\":{\"level\":"
                     << settings.compressionLevel << ",\"checksum\":false}}";
            }
            json << "]}}]\n}\n";
            return json.str();
        }
    }

    // Own the queues workers and active series state
    struct ZarrWriter::Impl
    {
        void setWorkerError(std::string error)
        {
            {
                std::lock_guard lock(stateMutex);
                if (!workerError.empty())
                {
                    return;
                }
                workerError = error.empty() ? "OME-Zarr worker failed" : std::move(error);
            }
            if (frameQueue)
            {
                frameQueue->abort();
            }
        }

        std::string currentWorkerError() const
        {
            std::lock_guard lock(stateMutex);
            return workerError;
        }

        bool writeMetadata(std::string& error) const
        {
            if (settings.positionCount > 1
                && (!writeTextFile(settings.outputPath / "zarr.json", rootGroupMetadata(), error)
                    || !writeTextFile(settings.outputPath / "OME" / "zarr.json",
                                      seriesGroupMetadata(seriesNames),
                                      error)))
            {
                return false;
            }
            for (int position = 0; position < settings.positionCount; ++position)
            {
                const std::filesystem::path groupPath = position == 0 && settings.positionCount == 1
                    ? settings.outputPath
                    : settings.outputPath / seriesNames[static_cast<std::size_t>(position)];
                if (!writeTextFile(groupPath / "zarr.json",
                                   groupMetadata(settings,
                                                 seriesMetadata[static_cast<std::size_t>(position)],
                                                 position),
                                   error))
                {
                    return false;
                }
                for (std::size_t level = 0; level < levels.size(); ++level)
                {
                    if (!writeTextFile(groupPath / std::to_string(level) / "zarr.json",
                                       arrayMetadata(levels[level],
                                                     sizeT[static_cast<std::size_t>(position)]),
                                       error))
                    {
                        return false;
                    }
                }
            }
            return true;
        }

        // Write the full resolution plane and every coarser level derived from it
        bool processFrame(zarr::FrameQueue::Frame& frame, std::string& error)
        {
            const std::uint8_t* source = frame.data.data();
            std::vector<std::uint8_t> coarser;
            for (std::size_t level = 0; level < levels.size(); ++level)
            {
                if (level != 0 && !frame.zeroFill)
                {
                    const WriterSettings& finer = levels[level - 1];
                    const WriterSettings& current = levels[level];
                    std::vector<std::uint8_t> plane(
                        static_cast<std::size_t>(current.width)
                        * static_cast<std::size_t>(current.height)
                        * pixelTypeInfo(settings.pixelType).bytes);
                    zarr::downsample2x(settings.pixelType,
                                       source,
                                       finer.width,
                                       finer.height,
                                       plane.data());
                    coarser = std::move(plane);
                    source = coarser.data();
                }
                if (!processLevel(frame, level, levels[level], source, error))
                {
                    return false;
                }
            }
            return true;
        }

        // Split one plane of a resolution level into chunks and shards
        bool processLevel(zarr::FrameQueue::Frame& frame,
                          std::size_t level,
                          const WriterSettings& levelSettings,
                          const std::uint8_t* source,
                          std::string& error)
        {
            const int chunkWidthValue = chunkWidth(levelSettings);
            const int chunkHeightValue = chunkHeight(levelSettings);
            const int chunksX = chunkCount(levelSettings.width, chunkWidthValue);
            const int chunksY = chunkCount(levelSettings.height, chunkHeightValue);
            const int shardChunksX = shardChunkCount(chunksX,
                                                     settings.zarrShardWidthChunks);
            const int shardChunksY = shardChunkCount(chunksY,
                                                     settings.zarrShardHeightChunks);
            const int shardsX = chunkCount(chunksX, shardChunksX);
            const int shardsY = chunkCount(chunksY, shardChunksY);
            const std::size_t sampleBytes = pixelTypeInfo(settings.pixelType).bytes;
            const std::size_t sourceStride = static_cast<std::size_t>(levelSettings.width)
                * sampleBytes;
            const std::size_t chunkBytes = static_cast<std::size_t>(chunkWidthValue)
                * static_cast<std::size_t>(chunkHeightValue) * sampleBytes;
            const std::size_t chunksPerShard = static_cast<std::size_t>(shardChunksX)
                * static_cast<std::size_t>(shardChunksY);
            for (int shardY = 0; shardY < shardsY; ++shardY)
            {
                for (int shardX = 0; shardX < shardsX; ++shardX)
                {
                    const std::filesystem::path shardPath = frame.groupPath / std::to_string(level) / "c"
                        / std::to_string(frame.t) / std::to_string(frame.c)
                        / std::to_string(frame.z) / std::to_string(shardY)
                        / std::to_string(shardX);
                    auto shard = std::make_shared<zarr::Shard>(shardPath,
                                                               chunksPerShard,
                                                               handlePool);
                    for (int localChunkY = 0; localChunkY < shardChunksY; ++localChunkY)
                    {
                        for (int localChunkX = 0; localChunkX < shardChunksX; ++localChunkX)
                        {
                            const int chunkX = shardX * shardChunksX + localChunkX;
                            const int chunkY = shardY * shardChunksY + localChunkY;
                            const std::size_t chunkIndex =
                                static_cast<std::size_t>(localChunkY) * shardChunksX
                                + static_cast<std::size_t>(localChunkX);
                            if (frame.zeroFill || chunkX >= chunksX || chunkY >= chunksY)
                            {
                                if (!shard->skipChunk(chunkIndex, error))
                                {
                                    return false;
                                }
                                continue;
                            }

                            const int sourceX = chunkX * chunkWidthValue;
                            const int sourceY = chunkY * chunkHeightValue;
                            const int copyWidth = (std::min)(chunkWidthValue,
                                                            levelSettings.width - sourceX);
                            const int copyHeight = (std::min)(chunkHeightValue,
                                                             levelSettings.height - sourceY);
                            auto chunk = std::make_shared<zarr::Chunk>(chunkBytes,
                                                                      sampleBytes);
                            chunk->writeRows(
                                0,
                                source + static_cast<std::size_t>(sourceY) * sourceStride
                                    + static_cast<std::size_t>(sourceX) * sampleBytes,
                                sourceStride,
                                static_cast<std::size_t>(copyWidth) * sampleBytes,
                                static_cast<std::size_t>(chunkWidthValue) * sampleBytes,
                                static_cast<std::size_t>(copyHeight));
                            if (!chunk->hasData())
                            {
                                if (!shard->skipChunk(chunkIndex, error))
                                {
                                    return false;
                                }
                                continue;
                            }
                            // Pass each completed chunk to exactly one worker
                            if (!threadPool->push(
                                    [this, shard, chunk, chunkIndex](std::string& taskError)
                                    {
                                        std::vector<std::uint8_t> payload;
                                        if (!chunk->compressAndTake(settings.enableCompression,
                                                                    settings.compressionLevel,
                                                                    payload,
                                                                    taskError))
                                        {
                                            return false;
                                        }
                                        return shard->writeChunk(chunkIndex,
                                                                 payload,
                                                                 taskError);
                                    }))
                            {
                                error = currentWorkerError();
                                if (error.empty())
                                {
                                    error = "OME-Zarr worker pool stopped accepting chunks";
                                }
                                return false;
                            }
                        }
                    }
                }
            }
            return true;
        }

        // Forward queued frames to chunk workers
        void consumeFrames()
        {
            zarr::FrameQueue::Frame frame;
            while (frameQueue->pop(frame))
            {
                std::string error;
                bool success = false;
                try
                {
                    success = processFrame(frame, error);
                }
                catch (const std::exception& exception)
                {
                    error = exception.what();
                }
                frameQueue->finish(frame);
                if (success)
                {
                    continue;
                }
                setWorkerError(std::move(error));
                return;
            }
        }

        WriterSettings settings;
        std::vector<std::string> seriesNames;
        std::vector<std::string> seriesMetadata;
        std::vector<std::int64_t> sizeT;
        std::vector<WriterSettings> levels;
        std::shared_ptr<zarr::FileHandlePool> handlePool;
        std::unique_ptr<zarr::FrameQueue> frameQueue;
        std::unique_ptr<zarr::ThreadPool> threadPool;
        std::thread frameConsumer;
        mutable std::mutex stateMutex;
        std::string workerError;
        bool open{false};
    };

    // Create an empty Zarr backend
    ZarrWriter::ZarrWriter()
        : m_impl(std::make_unique<Impl>())
    {
    }

    // Close any active Zarr output before destruction
    ZarrWriter::~ZarrWriter()
    {
        std::string ignored;
        close(ignored);
    }

    // Create metadata and start worker queues
    bool ZarrWriter::open(const WriterSettings& settings,
                          const std::vector<std::string>& seriesNames,
                          const std::vector<std::string>& seriesMetadata,
                          std::string& error)
    {
        if (m_impl->open && !close(error))
        {
            return false;
        }
        if (seriesNames.size() != static_cast<std::size_t>(settings.positionCount)
            || seriesMetadata.size() != static_cast<std::size_t>(settings.positionCount))
        {
            error = "OME-Zarr series metadata count is invalid";
            return false;
        }
        m_impl->settings = settings;
        m_impl->seriesNames = seriesNames;
        m_impl->seriesMetadata = seriesMetadata;
        m_impl->sizeT.assign(static_cast<std::size_t>(settings.positionCount), 0);
        m_impl->levels = pyramidLevels(settings);
        {
            std::lock_guard lock(m_impl->stateMutex);
            m_impl->workerError.clear();
        }

        if (!m_impl->writeMetadata(error))
        {
            return false;
        }

        const unsigned int hardwareThreads = (std::max)(1u, std::thread::hardware_concurrency());
        const unsigned int automaticWorkers = (std::min)(
            hardwareThreads > 1 ? hardwareThreads - 1 : 1u,
            8u);
        const unsigned int workerCount = settings.zarrWorkerCount == 0
            ? automaticWorkers
            : settings.zarrWorkerCount;
        const std::size_t frameBytes = static_cast<std::size_t>(settings.width)
            * static_cast<std::size_t>(settings.height)
            * pixelTypeInfo(settings.pixelType).bytes;
        const std::size_t automaticFrameCapacity = (std::clamp)(
            static_cast<std::size_t>(workerCount) * 2,
            std::size_t{2},
            std::size_t{8});
        const std::size_t byteCapacity = settings.zarrMaxQueuedFrameBytes == 0
            ? frameBytes * automaticFrameCapacity
            : settings.zarrMaxQueuedFrameBytes;
        const std::size_t frameCapacity = settings.zarrMaxQueuedFrameBytes == 0
            ? automaticFrameCapacity
            : (std::max)(std::size_t{1}, byteCapacity / frameBytes);
        try
        {
            m_impl->handlePool = std::make_shared<zarr::FileHandlePool>();
            m_impl->frameQueue = std::make_unique<zarr::FrameQueue>(
                frameCapacity,
                byteCapacity);
            m_impl->threadPool = std::make_unique<zarr::ThreadPool>(
                workerCount,
                static_cast<std::size_t>(workerCount) * 2,
                [this](std::string workerError)
                {
                    m_impl->setWorkerError(std::move(workerError));
                });
            m_impl->frameConsumer = std::thread([this]
            {
                m_impl->consumeFrames();
            });
        }
        catch (const std::exception& exception)
        {
            if (m_impl->frameQueue)
            {
                m_impl->frameQueue->close();
            }
            if (m_impl->frameConsumer.joinable())
            {
                m_impl->frameConsumer.join();
            }
            if (m_impl->threadPool)
            {
                m_impl->threadPool->awaitStop();
            }
            m_impl->threadPool.reset();
            m_impl->frameQueue.reset();
            m_impl->handlePool.reset();
            error = "Failed to start OME-Zarr workers: " + std::string(exception.what());
            return false;
        }
        m_impl->open = true;
        return true;
    }

    // Queue one frame for asynchronous storage
    bool ZarrWriter::append(int positionIndex,
                            std::int64_t t,
                            int c,
                            int z,
                            const void* data,
                            std::size_t sourceStride,
                            std::string& error)
    {
        if (!m_impl->open)
        {
            error = "OME-Zarr writer is not open";
            return false;
        }
        const std::filesystem::path groupPath = positionIndex == 0
            && m_impl->settings.positionCount == 1
            ? m_impl->settings.outputPath
            : m_impl->settings.outputPath
                / m_impl->seriesNames[static_cast<std::size_t>(positionIndex)];

        zarr::FrameQueue::Frame frame;
        frame.groupPath = groupPath;
        frame.t = t;
        frame.c = c;
        frame.z = z;
        frame.zeroFill = data == nullptr;
        if (data != nullptr)
        {
            const std::size_t sampleBytes = pixelTypeInfo(m_impl->settings.pixelType).bytes;
            const std::size_t rowBytes = static_cast<std::size_t>(m_impl->settings.width)
                * sampleBytes;
            frame.data = m_impl->frameQueue->acquireBuffer(
                rowBytes * static_cast<std::size_t>(m_impl->settings.height));
            if (sourceStride == rowBytes)
            {
                std::memcpy(frame.data.data(), data, frame.data.size());
            }
            else
            {
                const auto* source = static_cast<const std::uint8_t*>(data);
                for (int row = 0; row < m_impl->settings.height; ++row)
                {
                    std::memcpy(frame.data.data() + static_cast<std::size_t>(row) * rowBytes,
                                source + static_cast<std::size_t>(row) * sourceStride,
                                rowBytes);
                }
            }
        }

        if (!m_impl->frameQueue->push(std::move(frame)))
        {
            error = m_impl->currentWorkerError();
            if (error.empty())
            {
                error = "OME-Zarr writer is closing";
            }
            return false;
        }
        m_impl->sizeT[static_cast<std::size_t>(positionIndex)] = (std::max)(
            m_impl->sizeT[static_cast<std::size_t>(positionIndex)], t + 1);
        return true;
    }

    // Wait for workers and checkpoint metadata
    bool ZarrWriter::flush(std::string& error)
    {
        if (!m_impl->open)
        {
            error = "OME-Zarr writer is not open";
            return false;
        }
        if (!m_impl->frameQueue->waitIdle() || !m_impl->threadPool->waitIdle())
        {
            error = m_impl->currentWorkerError();
            if (error.empty())
            {
                error = "Failed to flush OME-Zarr workers";
            }
            return false;
        }
        error = m_impl->currentWorkerError();
        if (!error.empty())
        {
            return false;
        }
        return m_impl->writeMetadata(error);
    }

    // Drain workers and finalize metadata
    bool ZarrWriter::close(std::string& error)
    {
        if (!m_impl->open)
        {
            return true;
        }
        m_impl->frameQueue->close();
        if (m_impl->frameConsumer.joinable())
        {
            m_impl->frameConsumer.join();
        }
        m_impl->threadPool->awaitStop();
        m_impl->open = false;

        std::string workerError = m_impl->currentWorkerError();
        const bool metadataWritten = workerError.empty() && m_impl->writeMetadata(error);
        m_impl->threadPool.reset();
        m_impl->frameQueue.reset();
        m_impl->handlePool.reset();
        if (!workerError.empty())
        {
            error = std::move(workerError);
            return false;
        }
        return metadataWritten;
    }
}
