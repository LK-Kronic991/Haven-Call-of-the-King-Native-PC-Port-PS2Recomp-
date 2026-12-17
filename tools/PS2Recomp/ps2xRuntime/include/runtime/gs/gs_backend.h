#pragma once

#include "runtime/gs/gs_types.h"
#include "runtime/gs/haven_native_draw.h" // haven-local

#include <cstdint>
#include <vector>

class GSRasterBackend
{
public:
    virtual ~GSRasterBackend() = default;

    virtual void Initialize(uint8_t *vram, uint32_t vramSize) = 0;
    virtual void Reset() = 0;

    virtual void Submit(const GSPrimitiveBatch &batch) = 0;
    // haven-local: direct native strip/fan submission (default unpacks to Submit() for CPU/sink backends)
    virtual void SubmitNativeStrip(const GSDrawState &state, const HavenNativeVertex *verts, uint32_t count)
    {
        if (!verts || count < 2u) return;
        GSPrimitiveBatch batch{};
        batch.state = state;
        batch.vertexCount = 3u;
        auto cvt = [](const HavenNativeVertex &nv) -> GSVertex {
            GSVertex v{};
            v.x = nv.x; v.y = nv.y; v.z = nv.z; v.s = nv.s; v.t = nv.t; v.q = nv.q;
            v.r = static_cast<uint8_t>(nv.rgba & 0xFFu); v.g = static_cast<uint8_t>((nv.rgba >> 8) & 0xFFu);
            v.b = static_cast<uint8_t>((nv.rgba >> 16) & 0xFFu); v.a = static_cast<uint8_t>((nv.rgba >> 24) & 0xFFu);
            v.u = nv.u; v.v = nv.v; v.fog = nv.fog;
            return v;
        };
        if (state.prim.type == GS_PRIM_SPRITE) {
            batch.vertexCount = 2u;
            for (uint32_t i = 0; i + 1u < count; i += 2u) if (!verts[i + 1u].adc) {
                batch.vertices[0] = cvt(verts[i]); batch.vertices[1] = cvt(verts[i + 1u]);
                Submit(batch);
            }
        } else if (count < 3u) {
            return;
        } else if (state.prim.type == GS_PRIM_TRIANGLE) {
            for (uint32_t i = 0; i + 2u < count; i += 3u) if (!verts[i + 2u].adc) {
                batch.vertices[0] = cvt(verts[i]); batch.vertices[1] = cvt(verts[i + 1u]); batch.vertices[2] = cvt(verts[i + 2u]);
                Submit(batch);
            }
        } else if (state.prim.type == GS_PRIM_TRISTRIP) {
            for (uint32_t i = 2u; i < count; ++i) if (!verts[i].adc) {
                batch.vertices[0] = cvt(verts[i - 2u]); batch.vertices[1] = cvt(verts[i - 1u]); batch.vertices[2] = cvt(verts[i]);
                Submit(batch);
            }
        } else if (state.prim.type == GS_PRIM_TRIFAN) {
            batch.vertices[0] = cvt(verts[0]);
            for (uint32_t i = 2u; i < count; ++i) if (!verts[i].adc) {
                batch.vertices[1] = cvt(verts[i - 1u]); batch.vertices[2] = cvt(verts[i]);
                Submit(batch);
            }
        }
    }
    virtual void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) = 0;

    virtual void BeginTransfer(const GSTransferCommand &command) = 0;
    virtual void UploadImage(const uint8_t *data, uint32_t sizeBytes) = 0;

    virtual void Flush() = 0;
    virtual void TextureFlush() = 0;
    virtual void Sync(GSSyncReason reason) = 0;
    virtual PresentationFrame Present(const GSPresentationRequest &request) = 0;

    virtual bool ClearFramebuffer(const GSContext &context, uint32_t rgba) = 0;
    virtual uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) = 0;

    virtual uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const = 0;
    virtual void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) = 0;
    virtual void SnapshotVram(std::vector<uint8_t> &out) const = 0;
    virtual GSTransferSnapshot GetTransferSnapshot() const = 0;
};
