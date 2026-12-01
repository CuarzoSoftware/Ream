#include <CZ/Ream/SK/RSKFormat.h>
#include <CZ/Ream/GL/RGLImage.h>
#include <CZ/Ream/RDMABufferInfo.h>
#include <CZ/Ream/RResourceTracker.h>
#include <CZ/Ream/RCore.h>
#include <CZ/Ream/RLog.h>
#include <CZ/Ream/RSync.h>
#include <CZ/Ream/RLockGuard.h>

#include <CZ/Ream/RS/RRSImage.h>
#include <CZ/Ream/VK/RVKImage.h>

#include <CZ/skia/core/SkPixelRef.h>
#include <CZ/skia/core/SkCanvas.h>
#include <CZ/skia/core/SkStream.h>
#include <CZ/skia/core/SkImageInfo.h>
#include <CZ/skia/core/SkBitmap.h>
#include <CZ/skia/core/SkImage.h>
#include <CZ/skia/codec/SkEncodedImageFormat.h>
#include <CZ/skia/codec/SkCodec.h>
#include <CZ/skia/modules/svg/include/SkSVGDOM.h>

using namespace CZ;

std::shared_ptr<RImage> RImage::Make(SkISize size, const RDRMFormat &format, const RImageConstraints *constraints) noexcept
{
    auto core { RCore::Get() };

    if (!core)
    {
        RLog(CZError, CZLN, "Missing RCore");
        return {};
    }

    if (core->graphicsAPI() == RGraphicsAPI::GL)
        return RGLImage::Make(size, format, constraints);
    else if (core->graphicsAPI() == RGraphicsAPI::RS)
        return RRSImage::Make(size, format, constraints);
    else if (core->graphicsAPI() == RGraphicsAPI::VK)
        return RVKImage::Make(size, format, constraints);

    return {};
}

std::shared_ptr<RImage> RImage::MakeFromPixels(const RPixelBufferInfo &info, const RDRMFormat &format, const RImageConstraints *constraints) noexcept
{
    auto core { RCore::Get() };

    if (!core)
    {
        RLog(CZError, CZLN, "Missing RCore");
        return {};
    }

    RImageConstraints cons {};

    if (constraints)
        cons = *constraints;

    if (!cons.allocator)
        cons.allocator = core->mainDevice();

    cons.writeFormats.emplace(info.format);

    auto image { Make(info.size, format, &cons) };

    if (!image)
        return {};

    RPixelBufferRegion region {};
    region.pixels = info.pixels;
    region.region.setRect(SkIRect::MakeSize(info.size));
    region.format = info.format;
    region.stride = info.stride;

    if (!image->writePixels(region))
        return {};

    return image;
}

static std::shared_ptr<RImage> LoadImage(SkColorType skFormat, const std::filesystem::path &path, const RDRMFormat &format, SkISize size, const RImageConstraints *constraints) noexcept
{
    SkBitmap bitmap;
    SkSize finalSize = SkSize::Make(SkIntToScalar(size.width()), SkIntToScalar(size.height()));
    bool haveFinalSize = (size.width() > 0 && size.height() > 0);
    sk_sp<SkData> data = SkData::MakeFromFileName(path.c_str());

    if (!data)
    {
        RLog(CZDebug, CZLN, "Failed to open image file: {}", path.c_str());
        return {};
    }

    auto codec = SkCodec::MakeFromData(data);

    if (!codec)
    {
        RLog(CZDebug, CZLN, "Failed to create codec for image file: {}", path.c_str());
        return {};
    }

    SkISize srcSize = codec->dimensions();

    if (!haveFinalSize)
        finalSize.set(SkIntToScalar(srcSize.width()), SkIntToScalar(srcSize.height()));

    if (finalSize.fWidth <= 0 || finalSize.fHeight <= 0)
    {
        RLog(CZDebug, CZLN, "The image has invalid dimensions: {}", path.c_str());
        return {};
    }

    SkISize finalPixelSize = SkISize::Make(
        SkScalarCeilToInt(finalSize.fWidth),
        SkScalarCeilToInt(finalSize.fHeight)
    );

    // Decode into a temporary SkImage first (preserves original orientation/color),
    // then draw it into the target bitmap with scaling/conversion.
    sk_sp<SkImage> srcImage = SkImages::DeferredFromEncodedData(data);

    if (!srcImage)
    {
        RLog(CZDebug, CZLN, "Failed to decode image file: {}", path.c_str());
        return {};
    }

    SkImageInfo info = SkImageInfo::Make(
        finalPixelSize,
        skFormat,
        kPremul_SkAlphaType
        );

    if (!bitmap.tryAllocPixels(info)) {
        RLog(CZDebug, CZLN, "Failed to allocate SkBitmap pixels for raster image");
        return {};
    }

    SkCanvas canvas{ bitmap };
    canvas.clear(SK_ColorTRANSPARENT);

    // Draw the source image (full) into the target rect with filtering: smaller through mipmaps
    // (antialiased, not aliased like plain sampling), larger with bilinear interpolation.
    SkRect srcRect = SkRect::MakeIWH(srcSize.width(), srcSize.height());
    SkRect dstRect = SkRect::MakeIWH(finalPixelSize.width(), finalPixelSize.height());
    SkPaint paint;
    paint.setAntiAlias(true);
    const bool smaller { finalPixelSize.width() < srcSize.width() || finalPixelSize.height() < srcSize.height() };
    const SkSamplingOptions sampling { smaller ? SkSamplingOptions(SkFilterMode::kLinear, SkMipmapMode::kLinear)
                                               : SkSamplingOptions(SkFilterMode::kLinear) };
    canvas.drawImageRect(srcImage, srcRect, dstRect, sampling, &paint, SkCanvas::kFast_SrcRectConstraint);

    // At this point bitmap has the rendered image (SVG or raster), in desired format/size.
    if (!bitmap.pixelRef() || !bitmap.readyToDraw()) {
        RLog(CZDebug, CZLN, "Bitmap not ready after image processing: {}", path.c_str());
        return {};
    }

    const SkISize pixelSize{ bitmap.pixelRef()->width(), bitmap.pixelRef()->height() };

    RPixelBufferInfo pixInfo{};
    pixInfo.pixels = static_cast<UInt8*>(bitmap.pixelRef()->pixels());
    pixInfo.stride = bitmap.pixelRef()->rowBytes();
    pixInfo.format = format.format();
    pixInfo.size = pixelSize;
    return RImage::MakeFromPixels(pixInfo, format, constraints);
}

static std::shared_ptr<RImage> LoadSVG(SkColorType skFormat, const std::filesystem::path &path, const RDRMFormat &format, SkISize size, const RImageConstraints *constraints) noexcept
{
    auto stream { SkMemoryStream::MakeFromFile(path.c_str()) };

    if (!stream)
    {
        RLog(CZDebug, CZLN, "Failed to create SkMemoryStream from file: {}", path.c_str());
        return {};
    }

    auto dom { SkSVGDOM::MakeFromStream(*stream) };

    if (!dom)
    {
        RLog(CZDebug, CZLN, "Failed to create SkSVGDOM from file: {}", path.c_str());
        return {};
    }

    // Intrinsic size of the root <svg>, from its absolute width/height attributes. This is (0,0)
    // when width/height are missing or given in relative units (e.g. "100%"), which is the case for
    // the many icons that only declare a viewBox. Capture it BEFORE setContainerSize() changes it.
    const SkSize intrinsicSize { dom->containerSize() };

    SkSize finalSize
    {
        size.fWidth > 0 ? SkIntToScalar(size.width()) : intrinsicSize.width(),
        size.fHeight > 0 ? SkIntToScalar(size.height()) : intrinsicSize.height()
    };

    // With no explicit size and no absolute intrinsic size, fall back to the viewBox extents.
    if ((finalSize.fWidth <= 0 || finalSize.fHeight <= 0) && dom->getRoot())
    {
        const SkTLazy<SkRect> &viewBox { dom->getRoot()->getViewBox() };

        if (viewBox.isValid())
        {
            if (finalSize.fWidth <= 0)  finalSize.fWidth  = viewBox->width();
            if (finalSize.fHeight <= 0) finalSize.fHeight = viewBox->height();
        }
    }

    if (finalSize.fWidth <= 0 || finalSize.fHeight <= 0)
    {
        RLog(CZDebug, CZLN, "The image has invalid dimensions: {}", path.c_str());
        return {};
    }

    // Resolve the initial viewport to the target size. This is what was missing: for roots with
    // relative units or only a viewBox, render() would otherwise use a 0x0 viewport and draw
    // nothing. For roots with absolute dimensions this has no effect (the viewport is fixed) and we
    // scale the canvas below instead.
    dom->setContainerSize(finalSize);

    SkImageInfo info
    {
        SkImageInfo::Make(
            finalSize.toCeil(),
            skFormat,
            kPremul_SkAlphaType)
    };

    SkBitmap bitmap;
    if (!bitmap.tryAllocPixels(info))
    {
        RLog(CZDebug, CZLN, "Failed to allocate SkBitmap pixels");
        return {};
    }

    SkCanvas canvas { bitmap };
    canvas.clear(SK_ColorTRANSPARENT);

    // Roots with absolute dimensions ignore setContainerSize() and render() draws at their intrinsic
    // size, so scale up/down to reach finalSize (this is the only path that worked before). Roots
    // with relative/viewBox-only sizes were already mapped into finalSize by setContainerSize(), so
    // no extra scaling is applied.
    if (intrinsicSize.width() > 0 && intrinsicSize.height() > 0)
        canvas.scale(finalSize.fWidth / intrinsicSize.width(),
                     finalSize.fHeight / intrinsicSize.height());

    dom->render(&canvas);

    const SkISize pixelSize { bitmap.pixelRef()->width(), bitmap.pixelRef()->height() };

    RPixelBufferInfo pixInfo {};
    pixInfo.pixels = (UInt8*)bitmap.pixelRef()->pixels();
    pixInfo.stride = bitmap.pixelRef()->rowBytes();
    pixInfo.format = format.format();
    pixInfo.size = pixelSize;
    return RImage::MakeFromPixels(pixInfo, format, constraints);
}


std::shared_ptr<RImage> RImage::LoadFile(const std::filesystem::path &path, const RDRMFormat &format, SkISize size, const RImageConstraints *constraints) noexcept
{
    const SkColorType skFormat { RSKFormat::FromDRM(format.format()) };

    if (skFormat == kUnknown_SkColorType)
    {
        RLog(CZError, CZLN, "Could not find DRM -> SkColorType mapping for format {}", RDRMFormat::FormatName(format.format()));
        return {};
    }

    auto core { RCore::Get() };

    if (!core)
    {
        RLog(CZError, CZLN, "Missing RCore");
        return {};
    }

    std::shared_ptr<RImage> image { LoadImage(skFormat, path, format, size, constraints) };
    if (image) return image;
    image = LoadSVG(skFormat, path, format, size, constraints);

    if (!image)
        RLog(CZError, CZLN, "Failed to load image: {}", path.c_str());

    return image;
}

std::shared_ptr<RImage> RImage::FromDMA(const RDMABufferInfo &info, CZOwn ownership, const RImageConstraints *constraints) noexcept
{
    auto core { RCore::Get() };

    if (!core)
    {
        RLog(CZError, CZLN, "Missing RCore");
        goto fail;
    }

    if (core->graphicsAPI() == RGraphicsAPI::GL)
        return RGLImage::FromDMA(info, ownership, constraints);
    else if (core->graphicsAPI() == RGraphicsAPI::VK)
        return RVKImage::FromDMA(info, ownership, constraints);
    else if (core->graphicsAPI() == RGraphicsAPI::RS)
        return RRSImage::FromDMA(info, ownership, constraints);

fail:
    if (ownership == CZOwn::Own)
    {
        auto copy { info };
        copy.closeFds();
    }

    return {};
}

std::shared_ptr<RGLImage> RImage::asGL() const noexcept
{
    return std::dynamic_pointer_cast<RGLImage>(m_self.lock());
}

std::shared_ptr<RRSImage> RImage::asRS() const noexcept
{
    return std::dynamic_pointer_cast<RRSImage>(m_self.lock());
}

std::shared_ptr<RVKImage> RImage::asVK() const noexcept
{
    return std::dynamic_pointer_cast<RVKImage>(m_self.lock());
}

RImage::~RImage() noexcept
{
    RResourceTrackerSub(RResourceType::RImageRes);
}

RImage::RImage(std::shared_ptr<RCore> core, RDevice *device, SkISize size, const RFormatInfo *formatInfo, SkAlphaType alphaType, RModifier modifier) noexcept :
    m_size(size),
    m_formatInfo(formatInfo),
    m_alphaType(alphaType),
    m_modifier(modifier),
    m_allocator(device),
    m_core(core)
{
    assert(formatInfo);
    assert(SkAlphaTypeIsValid(alphaType));
    assert(!size.isEmpty());
    assert(device);
    assert(core);
    RResourceTrackerAdd(RResourceType::RImageRes);
}

std::shared_ptr<RSync> RImage::readSync() noexcept
{
    RLockGuard lock {};
    return m_readSync;
}

void RImage::setReadSync(std::shared_ptr<RSync> sync) noexcept
{
    RLockGuard lock {};
    auto prev { std::move(m_readSync) };
    m_readSync = sync;

    // Nothing else pending, or it's earlier in the same command stream (sync implies it)
    if (!prev || !sync || prev == sync || sync->follows(*prev))
        return;

    /* Read by another thread or device (e.g. two outputs showing the same client buffer, each one
     * rendered by its own thread): don't forget it, or a writer waiting for readSync() (e.g. the
     * client, once its buffer is released) could overwrite the image while it's still read. */
    if (prev->cpuWait(0) == 1)
        return; // Done already

    if (auto merged { RSync::Merge(*prev, *sync, sync->device()) })
    {
        m_readSync = merged;
        return;
    }

    // Can't be merged (not exportable): wait here instead (bounded, in case it was never flushed)
    if (prev->cpuWait(100) != 1)
        RLog(CZWarning, CZLN, "A pending read of the image may not have ended");
}
