// haven-local: GS command recorder. Press F9 in the game window to record the next
// PS2X_GS_RECORD_FRAMES (default 20) frames of everything sent to the GS backend into
// gs_record_1.bin, gs_record_2.bin, ... in the working folder (each capped at ~380 MB). Used to test the GPU renderer
// against the software one outside the game. Included at the end of gs_cpu_backend.cpp.
#include <atomic>
#include <cstdio>

namespace
{
    struct HavenGsRecorder
    {
        std::mutex lock;
        std::atomic<bool> armed{false};
        FILE *file = nullptr;
        uint32_t framesLeft = 0;
        uint64_t bytes = 0;
    };
    HavenGsRecorder &havenGsRecorder()
    {
        static HavenGsRecorder r;
        return r;
    }
    void havenRecWrite(HavenGsRecorder &r, const void *data, size_t size)
    {
        if (r.file && size)
        {
            std::fwrite(data, 1, size, r.file);
            r.bytes += size;
        }
    }
    void havenRecRecord(HavenGsRecorder &r, uint8_t kind, const void *payload, uint32_t size, const void *extra = nullptr, uint32_t extraSize = 0)
    {
        const uint32_t total = size + extraSize;
        havenRecWrite(r, &kind, 1);
        havenRecWrite(r, &total, 4);
        havenRecWrite(r, payload, size);
        havenRecWrite(r, extra, extraSize);
    }
}

extern std::atomic<int> g_havenVu1Capture; // haven_vu1_fast.inl

void havenGsRecordArm()
{
    HavenGsRecorder &r = havenGsRecorder();
    if (r.file == nullptr && !r.armed.exchange(true))
    {
        std::fprintf(stderr, "[haven-gsrec] F9: recording starts at the next frame\n");
        g_havenVu1Capture.store(1); // also capture the VU1 programs' inputs for the same moment
    }
}

void GSCpuBackend::HavenRecord(const Command &command)
{
    HavenGsRecorder &r = havenGsRecorder();
    // haven-local: PS2X_GS_RECORD_AT=N arms the recorder by itself at the N-th presented frame (no F9 needed).
    if (command.kind == Command::Kind::CaptureFrame)
    {
        static const long s_recordAt = []() { const char *v = std::getenv("PS2X_GS_RECORD_AT"); return v ? std::atol(v) : 0L; }();
        static long s_frames = 0;
        if (s_recordAt > 0 && ++s_frames == s_recordAt)
            havenGsRecordArm();
    }
    if (r.file == nullptr)
    {
        // Start on a frame boundary with no image transfer half done.
        if (!r.armed.load() || command.kind != Command::Kind::CaptureFrame)
            return;
        if (m_transferState.direction != 3u && m_transferState.copiedPixels < m_transferState.totalPixels)
            return;
        static int s_index = 0;
        char name[64];
        std::snprintf(name, sizeof(name), "gs_record_%d.bin", ++s_index);
        r.file = std::fopen(name, "wb");
        r.armed = false;
        if (!r.file)
        {
            std::fprintf(stderr, "[haven-gsrec] could not create the recording file\n");
            return;
        }
        static char captureBuffer[1024 * 1024];
        std::setvbuf(r.file, captureBuffer, _IOFBF, sizeof captureBuffer);
        const char *frames = std::getenv("PS2X_GS_RECORD_FRAMES");
        r.framesLeft = frames ? static_cast<uint32_t>(std::max(1, std::atoi(frames))) : 20u;
        r.bytes = 0;
        FlushNow(); // VRAM must hold everything drawn so far
        std::lock_guard<std::mutex> guard(m_mutex);
        const uint32_t header[8] = {0x52534748u /* HGSR */, 1u, m_vramSize,
                                    static_cast<uint32_t>(sizeof(GSPrimitiveBatch)), static_cast<uint32_t>(sizeof(GSTransferCommand)),
                                    static_cast<uint32_t>(sizeof(GSContext)), static_cast<uint32_t>(sizeof(GSPresentationRequest)),
                                    static_cast<uint32_t>(sizeof(GSTex0Reg))};
        havenRecWrite(r, header, sizeof(header));
        havenRecWrite(r, m_vram, m_vramSize);
        havenRecWrite(r, m_clut.data(), sizeof(m_clut));
        havenRecWrite(r, m_clutCbp.data(), sizeof(m_clutCbp));
        std::fprintf(stderr, "[haven-gsrec] recording %u frames to %s\n", r.framesLeft, name);
    }
    switch (command.kind)
    {
    case Command::Kind::Submit: havenRecRecord(r, 1, &command.batch, sizeof(command.batch)); break;
    case Command::Kind::LoadClut: havenRecRecord(r, 2, &command.tex0, sizeof(command.tex0), &command.texclut, sizeof(command.texclut)); break;
    case Command::Kind::BeginTransfer: havenRecRecord(r, 3, &command.transfer, sizeof(command.transfer)); break;
    case Command::Kind::UploadImage: havenRecRecord(r, 4, command.data.data(), static_cast<uint32_t>(command.data.size())); break;
    case Command::Kind::TextureFlush: havenRecRecord(r, 5, nullptr, 0); break;
    case Command::Kind::ClearFramebuffer: havenRecRecord(r, 6, &command.context, sizeof(command.context), command.args, 4); break;
    case Command::Kind::WriteVram: havenRecRecord(r, 7, command.args, sizeof(command.args)); break;
    // native VU1 renderer strips (the GL path's main input): GSDrawState then the HavenNativeVertex array
    case Command::Kind::HavenNativeStrip: havenRecRecord(r, 9, &command.batch.state, sizeof(command.batch.state), command.data.data(), static_cast<uint32_t>(command.data.size())); break;
    case Command::Kind::CaptureFrame:
        havenRecRecord(r, 8, &command.display, sizeof(command.display));
        if (r.framesLeft-- == 0u || r.bytes > 380ull * 1024ull * 1024ull)
        {
            std::fclose(r.file);
            r.file = nullptr;
            std::fprintf(stderr, "[haven-gsrec] recording finished (%.0f MB)\n", r.bytes / 1048576.0);
        }
        break;
    default:
        break;
    }
}
