#include <CZ/Ream/GL/RGLImageWrap.h>
#include <CZ/Ream/RLog.h>
#include <CZ/Ream/GL/RGLPainter.h>
#include <CZ/Ream/GL/RGLDevice.h>
#include <CZ/Ream/GL/RGLMakeCurrent.h>
#include <CZ/Ream/GL/RGLImage.h>
#include <CZ/Ream/GL/RGLProgram.h>
#include <CZ/Ream/RSurface.h>
#include <CZ/Ream/RSync.h>
#include <CZ/Ream/RMatrixUtils.h>
#include <CZ/skia/core/SkMatrix.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <GLES3/gl3.h>
#include <cmath>

using namespace CZ;

static thread_local bool s_skiaGLStateDirty { false };

void RGLPainter::MarkSkiaGLStateDirty() noexcept
{
    s_skiaGLStateDirty = true;
}

void RGLPainter::SyncSkiaGLState() noexcept
{
    if (!s_skiaGLStateDirty)
        return;

    s_skiaGLStateDirty = false;
    ResetGLState();
}

void RGLPainter::ResetGLState() noexcept
{
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, 1.0f);
    glEnable(GL_BLEND);
    glEnable(GL_TEXTURE_2D);
    glEnable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_DITHER);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
    glDisable(GL_SAMPLE_COVERAGE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glCullFace(GL_BACK);
    glLineWidth(1);
    glHint(GL_GENERATE_MIPMAP_HINT, GL_FASTEST);
    glPolygonOffset(0, 0);
    glDepthFunc(GL_LESS);
    glDepthRangef(0, 1);
    glStencilMask(1);
    glDepthMask(GL_FALSE);
    glFrontFace(GL_CCW);
    glBlendColor(0, 0, 0, 0);
    glBlendEquation(GL_FUNC_ADD);
}

void RGLPainter::calcPosProj(RSurface *surface, bool flipY, SkScalar *outMat) const noexcept
{
    SkMatrix mat { RMatrixUtils::VirtualToNDC(
        geometry().transform,
        geometry().viewport,
        geometry().dst,
        surface->image()->size(),
        flipY) };
    mat.get9(outMat);
}

void RGLPainter::calcImageProj(const RDrawImageInfo &info, SkScalar *outMat) const noexcept
{
    SkMatrix mat = RMatrixUtils::VirtualToUV(SkRect::Make(info.dst), info.srcTransform, info.srcScale, info.src, info.image->size());
    mat.get9(outMat);
}

void RGLPainter::setScissors(RSurface *surface, bool flipY, const SkRegion &region) const noexcept
{
    SkRect virtualBounds { SkRect::Make(region.getBounds()) };

    SkMatrix toFB = RMatrixUtils::VirtualToImage(
        geometry().transform, geometry().viewport, geometry().dst);

    SkRect mapped;
    toFB.mapRect(&mapped, virtualBounds);

    if (flipY) {
        SkScalar top = mapped.top();
        SkScalar bottom = mapped.bottom();

        SkScalar flippedTop = surface->image()->size().height() - bottom;
        SkScalar flippedBottom = surface->image()->size().height() - top;
        mapped.setLTRB(
            mapped.left(),
            flippedTop,
            mapped.right(),
            flippedBottom
            );
    }

    // Integerize: floor min, ceil max to ensure we cover the entire region.
    int x0 = static_cast<int>(std::floor(mapped.left()));
    int y0 = static_cast<int>(std::floor(mapped.top()));
    int x1 = static_cast<int>(std::ceil(mapped.right()));
    int y1 = static_cast<int>(std::ceil(mapped.bottom()));

    // Clip to framebuffer bounds [0, fbWidth) x [0, fbHeight)
    x0 = std::clamp(x0, 0, surface->image()->size().width());
    y0 = std::clamp(y0, 0, surface->image()->size().height());
    x1 = std::clamp(x1, 0, surface->image()->size().width());
    y1 = std::clamp(y1, 0, surface->image()->size().height());

    int w = x1 - x0;
    int h = y1 - y0;
    if (w <= 0 || h <= 0)
        return; // nothing to draw

    glScissor(x0, y0, w, h);
}

void RGLPainter::bindTexture(RGLTexture tex, GLuint uniform, const RDrawImageInfo &info, GLuint slot) const noexcept
{
    glActiveTexture(GL_TEXTURE0 + slot);
    glBindSampler(slot, 0); // Skia messes with this...
    glBindTexture(tex.target, tex.id);
    glTexParameteri(tex.target, GL_TEXTURE_MIN_FILTER, info.minFilter == RImageFilter::Linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(tex.target, GL_TEXTURE_MAG_FILTER, info.magFilter == RImageFilter::Linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(tex.target, GL_TEXTURE_WRAP_S, RImageWrapToGL(info.wrapS));
    glTexParameteri(tex.target, GL_TEXTURE_WRAP_T, RImageWrapToGL(info.wrapT));
    glUniform1i(uniform, slot);
}

bool RGLPainter::drawImage(const RDrawImageInfo &imageInfo, const SkRegion *clip, const RDrawImageInfo *maskInfo) noexcept
{
    return drawImageImpl(imageInfo, nullptr, clip, maskInfo);
}

bool RGLPainter::drawImageRects(const RDrawImageInfo &imageInfo, const std::vector<RImageRect> &rects, const SkRegion *clip) noexcept
{
    if (rects.empty())
        return true;

    // A single rect: the regular path (no per-vertex coordinates needed)
    if (rects.size() == 1)
    {
        RDrawImageInfo info { imageInfo };
        info.src = rects[0].src;
        info.dst = rects[0].dst;
        return drawImageImpl(info, nullptr, clip, nullptr);
    }

    return drawImageImpl(imageInfo, &rects, clip, nullptr);
}

bool RGLPainter::drawImageImpl(const RDrawImageInfo &imageInfo, const std::vector<RImageRect> *rects, const SkRegion *clip, const RDrawImageInfo *maskInfo) noexcept
{
    if (blendMode() == RBlendMode::SrcOver && (factor().fA <= 0.f || opacity() <= 0.f))
        return true;

    auto surface { m_surface };

    if (!surface || !surface->image())
    {
        RLog(CZError, CZLN, "Invalid RSurface");
        return false;
    }

    auto image { imageInfo.image };

    if (!image)
    {
        RLog(CZError, CZLN, "Missing source RImage");
        return false;
    }

    // Several rects (drawImageRects()): each one clipped on its own, their union drawn at once
    SkRegion region;
    std::vector<SkRegion> rectRegions;

    if (rects)
    {
        rectRegions.reserve(rects->size());
        RDrawImageInfo info { imageInfo };

        for (const auto &r : *rects)
        {
            info.src = r.src;
            info.dst = r.dst;
            rectRegions.emplace_back(calcDrawImageRegion(surface.get(), info, clip, nullptr));
            region.op(rectRegions.back(), SkRegion::kUnion_Op);
        }
    }
    else
        region = calcDrawImageRegion(surface.get(), imageInfo, clip, maskInfo);

    if (region.isEmpty())
        return true; // Nothing to draw

    std::shared_ptr<RImage> mask;
    RGLTexture maskTex {};

    if (maskInfo)
    {
        mask = maskInfo->image;

        if (!mask)
        {
            RLog(CZError, CZLN, "Invalid mask");
            return false;
        }

        if (mask->alphaType() == SkAlphaType::kOpaque_SkAlphaType)
        {
            RLog(CZWarning, CZLN, "The mask's alpha type is Opaque. Ignoring it...");
            mask.reset();
            goto skipMask;
        }

        maskTex = maskInfo->image->asGL()->texture(device());

        if (maskTex.id == 0)
        {
            RLog(CZError, CZLN, "Failed to get GL texture from mask");
            return false;
        }

        if (mask->writeSync())
            mask->writeSync()->gpuWait(device());
    }

skipMask:

    if (image->writeSync())
        image->writeSync()->gpuWait(device());

    auto fb { surface->image()->asGL()->glFb(device()) };

    if (!fb.has_value())
    {
        device()->log(CZError, CZLN, "Failed to get GL framebuffer from RGLImage");
        return false;
    }

    auto tex { image->asGL()->texture(device()) };

    if (tex.id == 0)
    {
        device()->log(CZError, CZLN, "Failed to get GL texture from RGLImage");
        return false;
    }

    const EGLSurface eglSurface { surface->image()->asGL()->eglSurface(device()) };
    const auto current {
        eglSurface == EGL_NO_SURFACE ?
        RGLMakeCurrent::FromDevice(device(), true) :
        RGLMakeCurrent(device()->eglDisplay(), eglSurface, eglSurface, device()->eglContext())
    };

    SyncSkiaGLState();

    auto features { calcDrawImageFeatures(image, &tex, mask ? &maskTex : nullptr) };

    if (rects)
        features.add(RGLShader::VertexUV); // Each rect maps its own src
    const auto prog { RGLProgram::GetOrMake(device(), features) };

    if (!prog)
    {
        device()->log(CZError, CZLN, "Failed to create a GL program with the required features");
        return false;
    }

    // Color
    SkColor4f colorF { m_state.factor };

    if (blendMode() != RBlendMode::DstIn && features.has(RGLShader::ReplaceImageColor))
    {
        const SkColor4f replaceColorF { SkColor4f::FromColor(color()) };

        // The replacement color's alpha modulates the image's alpha (the image acts as a mask).
        colorF.fA *= m_state.opacity * replaceColorF.fA;

        // The shader outputs straight (unpremultiplied) RGB and the blend premultiplies by the
        // final alpha, so a premultiplied replacement color must be unpremultiplied first.
        if (m_state.options.has(ColorIsPremult) && replaceColorF.fA > 0.f)
        {
            colorF.fR *= replaceColorF.fR / replaceColorF.fA;
            colorF.fG *= replaceColorF.fG / replaceColorF.fA;
            colorF.fB *= replaceColorF.fB / replaceColorF.fA;
        }
        else
        {
            colorF.fR *= replaceColorF.fR;
            colorF.fG *= replaceColorF.fG;
            colorF.fB *= replaceColorF.fB;
        }
    }
    else
    {
        colorF.fA *= m_state.opacity;
    }

    /* Skip dummy user operations */
    if (image->alphaType() == kOpaque_SkAlphaType && !mask)
    {
        if (blendMode() == RBlendMode::DstIn)
        {
            if (colorF.fA == 1.f)
            {
                device()->log(CZTrace, "Skipping drawImage(DstIn, alpha = 1.f, Opaque): multiplying dst by 1.f is a noop");
                return true;
            }
            else
            {
                /* Avoid sampling if alpha is constant */
                save();
                reset();
                setBlendMode(RBlendMode::DstIn);
                setOpacity(colorF.fA);
                setColor(SK_ColorWHITE);
                setOptions(ColorIsPremult);
                const bool ret { drawColor(region) };
                restore();
                return ret;
            }
        } /* Tinting an opaque image is the same as drawing the tint (with its own alpha) as a solid color */
        else if (features.has(RGLShader::ReplaceImageColor))
        {
            return drawColor(region);
        }
    }

    prog->bind();
    glBindFramebuffer(GL_FRAMEBUFFER, fb.value());
    bindTexture(tex, prog->loc().image, imageInfo, 0);

    if (features.has(RGLShader::HasMask))
        bindTexture(maskTex, prog->loc().mask, *maskInfo, 1);

    if (features.has(RGLShader::HasFactorA))
        glUniform1f(prog->loc().factorA, colorF.fA);

    if (features.has(RGLShader::HasFactorR))
        glUniform1f(prog->loc().factorR, colorF.fR);

    if (features.has(RGLShader::HasFactorG))
        glUniform1f(prog->loc().factorG, colorF.fG);

    if (features.has(RGLShader::HasFactorB))
        glUniform1f(prog->loc().factorB, colorF.fB);

    // posProj
    SkScalar mat[9];
    calcPosProj(surface.get(), fb.value() == 0, mat);
    glUniformMatrix3fv(prog->loc().posProj, 1, GL_FALSE, mat);

    // imageProj (per vertex with several rects)
    if (!rects)
    {
        calcImageProj(imageInfo, mat);
        glUniformMatrix3fv(prog->loc().imageProj, 1, GL_FALSE, mat);
    }

    if (mask)
    {
        // maskProj
        calcImageProj(*maskInfo, mat);
        glUniformMatrix3fv(prog->loc().maskProj, 1, GL_FALSE, mat);
    }

    if (blendMode() == RBlendMode::Src)
    {
        if (features.has(RGLShader::ReplaceImageColor))
        {
            // The color is premult and HasFactorA is not set
            // but RGB must be multiplied by image.a and/or mask.a
            glEnable(GL_BLEND);
            glBlendEquation(GL_FUNC_ADD);
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ZERO, GL_ONE, GL_ZERO);
        }
        else
        {
            /* Even in this mode, we need to enable blending and convert the image to premultiplied */
            if (image->alphaType() == kUnpremul_SkAlphaType)
            {
                glEnable(GL_BLEND);
                glBlendEquation(GL_FUNC_ADD);
                glBlendFuncSeparate(GL_SRC_ALPHA, GL_ZERO, GL_ONE, GL_ZERO);
            }
            else
                glDisable(GL_BLEND);
        }
    }
    else if (blendMode() == RBlendMode::SrcOver)
    {
        if (features.has(RGLShader::ReplaceImageColor))
        {
            // The color is premult and HasFactorA is not set
            // but RGB must be multiplied by image.a and/or mask.a
            glEnable(GL_BLEND);
            glBlendEquation(GL_FUNC_ADD);
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        }
        else
        {
            if (image->alphaType() == kOpaque_SkAlphaType)
            {
                if (colorF.fA >= 1.f && !mask)
                    glDisable(GL_BLEND);
                else
                {
                    glEnable(GL_BLEND);
                    glBlendEquation(GL_FUNC_ADD);
                    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                }
            }
            else if (image->alphaType() == kUnpremul_SkAlphaType)
            {
                glEnable(GL_BLEND);
                glBlendEquation(GL_FUNC_ADD);
                glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            }
            else // Premult
            {
                glEnable(GL_BLEND);
                glBlendEquation(GL_FUNC_ADD);
                glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            }
        }
    }
    else // DstIn
    {
        /* We only care about A so the alphaType() doesn't matter.
         * This function exits earlier if the alpha type is Opaque
         * finalAlpha = 1.f and there is no mask */
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(GL_ZERO, GL_SRC_ALPHA);
    }

    std::vector<GLfloat> vbo, uvs;
    GLsizei vertices;

    if (rects)
    {
        // Each rect's region with its own texture coordinates
        for (size_t i = 0; i < rects->size(); i++)
        {
            const auto &r { (*rects)[i] };
            const SkMatrix toUV { RMatrixUtils::VirtualToUV(SkRect::Make(r.dst), imageInfo.srcTransform, imageInfo.srcScale, r.src, image->size()) };
            const std::vector<GLfloat> pos { genVBO(rectRegions[i]) };
            vbo.insert(vbo.end(), pos.begin(), pos.end());

            for (size_t v = 0; v < pos.size(); v += 2)
            {
                const SkPoint uv { toUV.mapXY(pos[v], pos[v + 1]) };
                uvs.push_back(uv.x());
                uvs.push_back(uv.y());
            }
        }

        vertices = GLsizei(vbo.size() / 2);
    }
    else
    {
        vbo = genVBO(region);
        vertices = GLsizei(region.computeRegionComplexity() * 6);
    }

    glEnableVertexAttribArray(prog->loc().pos);
    glVertexAttribPointer(prog->loc().pos, 2, GL_FLOAT, GL_FALSE, 0, vbo.data());

    if (rects)
    {
        glEnableVertexAttribArray(prog->loc().uv);
        glVertexAttribPointer(prog->loc().uv, 2, GL_FLOAT, GL_FALSE, 0, uvs.data());
    }

    const auto size { surface->image()->size() };
    glViewport(0, 0, size.width(), size.height());
    setScissors(surface.get(), fb == 0, region);
    glBlendEquation(GL_FUNC_ADD);
    glDrawArrays(GL_TRIANGLES, 0, vertices);
    glDisableVertexAttribArray(prog->loc().pos);

    if (rects)
        glDisableVertexAttribArray(prog->loc().uv);

    glUseProgram(0);
    markRead(image);

    if (mask)
        markRead(mask);

    return true;
}

bool RGLPainter::drawImageEffect(const RDrawImageInfo &imageInfo, ImageEffect effect, const SkRegion *clip, const RImageEffectParams &params) noexcept
{
    auto surface { m_surface };

    if (!surface || !surface->image())
    {
        RLog(CZError, CZLN, "Invalid RSurface");
        return false;
    }

    auto image { imageInfo.image };

    if (!image)
    {
        RLog(CZError, CZLN, "Missing source RImage");
        return false;
    }

    const SkRegion region { calcDrawImageRegion(surface.get(), imageInfo, clip, nullptr) };

    if (region.isEmpty())
        return true; // Nothing to draw

    if (image->writeSync())
        image->writeSync()->gpuWait(device());

    auto fb { surface->image()->asGL()->glFb(device()) };

    if (!fb.has_value())
    {
        device()->log(CZError, CZLN, "Failed to get GL framebuffer from RGLImage");
        return false;
    }

    auto tex { image->asGL()->texture(device()) };

    if (tex.id == 0)
    {
        device()->log(CZError, CZLN, "Failed to get GL texture from RGLImage");
        return false;
    }

    const EGLSurface eglSurface { surface->image()->asGL()->eglSurface(device()) };
    const auto current {
        eglSurface == EGL_NO_SURFACE ?
            RGLMakeCurrent::FromDevice(device(), true) :
            RGLMakeCurrent(device()->eglDisplay(), eglSurface, eglSurface, device()->eglContext())
    };

    SyncSkiaGLState();

    UInt32 features { RGLShader::HasImage  | RGLShader::HasPixelSize | (effect << 28) };

    if (tex.target == GL_TEXTURE_EXTERNAL_OES)
        features |= RGLShader::ImageExternal;

    const auto prog { RGLProgram::GetOrMake(device(), features) };

    if (!prog)
    {
        device()->log(CZError, CZLN, "Failed to create a GL program with the required features");
        return false;
    }

    prog->bind();
    glBindFramebuffer(GL_FRAMEBUFFER, fb.value());
    bindTexture(tex, prog->loc().image, imageInfo, 0);

    // posProj
    SkScalar mat[9];
    calcPosProj(surface.get(), fb.value() == 0, mat);
    glUniformMatrix3fv(prog->loc().posProj, 1, GL_FALSE, mat);

    // imageProj
    calcImageProj(imageInfo, mat);
    glUniformMatrix3fv(prog->loc().imageProj, 1, GL_FALSE, mat);

    // Taps mirrored into the valid area (the rest of the image may hold anything, e.g. not captured)
    SkMatrix uvMatrix;
    uvMatrix.set9(mat);
    const auto uvClamp { RImageEffectParams::CalcUVBounds(uvMatrix, imageInfo.dst, params.validRect, image->size()) };
    glUniform4fv(prog->loc().uvClamp, 1, uvClamp.data());

    // Tap step: one texel. The UVs span the whole texture (not just src), so it's relative to the
    // image size: the same blur whatever the src rect, its scale or the output's scale.
    if (effect == VibrancyH)
        glUniform1f(prog->loc().pixelSize, params.tapStep/SkScalar(image->size().width()));
    else
    {
        glUniform1f(prog->loc().pixelSize, params.tapStep/SkScalar(image->size().height()));
        glUniform4fv(prog->loc().colorMatrix, 3, params.colorMatrix.data());
    }

    glDisable(GL_BLEND);

    std::vector<GLfloat> vbo { genVBO(region) };
    glEnableVertexAttribArray(prog->loc().pos);
    glVertexAttribPointer(prog->loc().pos, 2, GL_FLOAT, GL_FALSE, 0, vbo.data());
    const auto size { surface->image()->size() };
    glViewport(0, 0, size.width(), size.height());
    setScissors(surface.get(), fb == 0, region);
    glBlendEquation(GL_FUNC_ADD);
    glDrawArrays(GL_TRIANGLES, 0, region.computeRegionComplexity() * 6);
    glDisableVertexAttribArray(prog->loc().pos);
    glUseProgram(0);
    markRead(image);
    return true;
}

RGLPainter::~RGLPainter() noexcept
{
    // The pass ended: one fence after all its draws (they run in order in this context)
    if (m_readImages.empty())
        return;

    auto sync { RSync::Make(device()) };

    for (auto &image : m_readImages)
        image->setReadSync(sync);
}

void RGLPainter::markRead(const std::shared_ptr<RImage> &image) noexcept
{
    if (!image)
        return;

    // Usually a few images, many draws each (e.g. the nine patches of a rounded rect)
    for (auto it { m_readImages.rbegin() }; it != m_readImages.rend(); ++it)
        if (it->get() == image.get())
            return;

    m_readImages.emplace_back(image);
}

std::vector<GLfloat> RGLPainter::genVBO(const SkRegion &region) const noexcept
{
    std::vector<GLfloat> vbo;
    vbo.resize(region.computeRegionComplexity() * 12);

    SkRegion::Iterator it { region };
    size_t i { 0 };
    while (!it.done())
    {
        // Triangle 1

        // Bottom left
        vbo[i++] = it.rect().fLeft;
        vbo[i++] = it.rect().fBottom;

        // Bottom right
        vbo[i++] = it.rect().fRight;
        vbo[i++] = it.rect().fBottom;

        // Top left
        vbo[i++] = it.rect().fLeft;
        vbo[i++] = it.rect().fTop;

        // Triangle 2

        // Top left
        vbo[i++] = it.rect().fLeft;
        vbo[i++] = it.rect().fTop;

        // Bottom right
        vbo[i++] = it.rect().fRight;
        vbo[i++] = it.rect().fBottom;

        // Top Right
        vbo[i++] = it.rect().fRight;
        vbo[i++] = it.rect().fTop;

        it.next();
    }

    return vbo;
}

SkRegion RGLPainter::calcDrawImageRegion(RSurface */*surface*/, const RDrawImageInfo &imageInfo, const SkRegion *clip, const RDrawImageInfo *maskInfo) const noexcept
{
    SkRegion region { geometry().viewport.roundOut() };
    region.op(imageInfo.dst, SkRegion::Op::kIntersect_Op);

    if (maskInfo)
        region.op(maskInfo->dst, SkRegion::Op::kIntersect_Op);

    if (clip)
        region.op(*clip, SkRegion::Op::kIntersect_Op);

    return region;
}

bool RGLPainter::drawColor(const SkRegion &userRegion) noexcept
{
    if (blendMode() == RBlendMode::SrcOver && (SkColorGetA(color()) == 0 || factor().fA <= 0.f || opacity() <= 0.f))
        return true;

    const auto surface { m_surface };

    if (!surface || !surface->image())
        return false;

    const SkIRect clipRect { geometry().viewport.roundOut() };

    SkRegion region;

    if (!region.op(clipRect, userRegion, SkRegion::kIntersect_Op))
        return true; // Empty

    const auto fb { surface->image()->asGL()->glFb(device()) };

    if (!fb.has_value())
    {
        device()->log(CZError, CZLN, "Failed to get GL framebuffer from RGLImage");
        return false;
    }

    const EGLSurface eglSurface { surface->image()->asGL()->eglSurface(device()) };
    const auto current {
        eglSurface == EGL_NO_SURFACE ?
            RGLMakeCurrent::FromDevice(device(), true) :
            RGLMakeCurrent(device()->eglDisplay(), eglSurface, eglSurface, device()->eglContext())
    };

    SyncSkiaGLState();

    // Always converted to premultiplied alpha
    const SkColor4f colorF { calcDrawColorColor() };

    if (m_state.blendMode == RBlendMode::DstIn && colorF.fA >= 1.f)
    {
        device()->log(CZTrace, "Skipping drawColor(DstIn, alpha = 1.f): multiplying dst by 1.f is a noop");
        return true;
    }

    const auto features { calcDrawColorFeatures(colorF.fA) };
    const auto prog { RGLProgram::GetOrMake(device(), features) };

    if (!prog)
    {
        device()->log(CZError, CZLN, "Failed to create a GL program with the required features");
        return false;
    }

    prog->bind();
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, fb.value());
    setDrawColorUniforms(features, prog, colorF);

    // posProj
    SkScalar matVals[9];
    calcPosProj(surface.get(), fb.value() == 0, matVals);
    glUniformMatrix3fv(prog->loc().posProj, 1, GL_FALSE, matVals);

    std::vector<GLfloat> vbo { genVBO(region) };
    glEnableVertexAttribArray(prog->loc().pos);
    glVertexAttribPointer(prog->loc().pos, 2, GL_FLOAT, GL_FALSE, 0, vbo.data());

    setDrawColorBlendFunc(features);

    glViewport(0, 0, surface->image()->size().width(), surface->image()->size().height());
    setScissors(surface.get(), fb == 0, region);


    glDrawArrays(GL_TRIANGLES, 0, region.computeRegionComplexity() * 6);
    glDisableVertexAttribArray(prog->loc().pos);
    glUseProgram(0);
    return true;
}

bool RGLPainter::setGeometry(const RSurfaceGeometry &geometry) noexcept
{
    // TODO: Optimize
    if (!geometry.isValid())
        return false;

    m_state.geometry = geometry;
    return true;
}

CZBitset<RGLShader::Features> RGLPainter::calcDrawImageFeatures(std::shared_ptr<RImage> image, RGLTexture *imageTex, RGLTexture *maskTex) const noexcept
{
    assert(image);
    assert(imageTex);

    CZBitset<RGLShader::Features> features {};
    features.add(RGLShader::HasImage);
    features.setFlag(RGLShader::ImageExternal, imageTex->target == GL_TEXTURE_EXTERNAL_OES);

    if (maskTex) // If the mask is opaque, this will always be nullptr
    {
        features.add(RGLShader::HasMask);
        features.setFlag(RGLShader::MaskExternal, maskTex->target == GL_TEXTURE_EXTERNAL_OES);
    }

    // In ReplaceImageColor mode the replacement color's alpha also folds into the final alpha.
    SkScalar factorA { m_state.factor.fA * m_state.opacity };
    if (blendMode() != RBlendMode::DstIn && m_state.options.has(ReplaceImageColor))
        factorA *= SkColor4f::FromColor(color()).fA;
    features.setFlag(RGLShader::HasFactorA, factorA != 1.f);

    switch (blendMode())
    {
    case RBlendMode::Src:
        features.add(RGLShader::BlendSrc);

        if (m_state.options.has(ReplaceImageColor))
        {
            // UNUSED: PremultSrc
            features.add(RGLShader::ReplaceImageColor | RGLShader::HasFactorR | RGLShader::HasFactorG | RGLShader::HasFactorB);
        }
        else
        {
            features.setFlag(RGLShader::PremultSrc, image->alphaType() == kPremul_SkAlphaType);
            features.setFlag(RGLShader::HasFactorR, m_state.factor.fR != 1.f);
            features.setFlag(RGLShader::HasFactorG, m_state.factor.fG != 1.f);
            features.setFlag(RGLShader::HasFactorB, m_state.factor.fB != 1.f);
        }
        break;
    case RBlendMode::SrcOver:
        features.add(RGLShader::BlendSrcOver);

        if (m_state.options.has(ReplaceImageColor))
        {
            // UNUSED: PremultSrc
            features.add(RGLShader::ReplaceImageColor | RGLShader::HasFactorR | RGLShader::HasFactorG | RGLShader::HasFactorB);
        }
        else
        {
            features.setFlag(RGLShader::PremultSrc, image->alphaType() == kPremul_SkAlphaType);
            features.setFlag(RGLShader::HasFactorR, m_state.factor.fR != 1.f);
            features.setFlag(RGLShader::HasFactorG, m_state.factor.fG != 1.f);
            features.setFlag(RGLShader::HasFactorB, m_state.factor.fB != 1.f);
        }
        break;
    case RBlendMode::DstIn:
        // UNUSED: PremultSrc, ReplaceImageColor, HasFactor{R,G,B}
        features.add(RGLShader::BlendDstIn);
        break;
    }

    return features;
}

CZBitset<RGLShader::Features> RGLPainter::calcDrawColorFeatures(SkScalar finalAlpha) const noexcept
{
    CZBitset<RGLShader::Features> features {};

    switch (blendMode())
    {
    case RBlendMode::Src: // glBlend disabled
        if (finalAlpha == 1.f)
            features.set(RGLShader::HasFactorR | RGLShader::HasFactorG | RGLShader::HasFactorB);
        else
            features.set(RGLShader::HasFactorR | RGLShader::HasFactorG | RGLShader::HasFactorB | RGLShader::HasFactorA);
        break;
    case RBlendMode::SrcOver:
        if (finalAlpha == 1.f) // glBlend disabled
            features.set(RGLShader::HasFactorR | RGLShader::HasFactorG | RGLShader::HasFactorB);
        else
            features.set(RGLShader::HasFactorR | RGLShader::HasFactorG | RGLShader::HasFactorB | RGLShader::HasFactorA);
        break;
    case RBlendMode::DstIn: // Only alpha is used
        features.set(RGLShader::HasFactorA);
        break;
    };

    return features;
}

void RGLPainter::setDrawColorUniforms(CZBitset<RGLShader::Features> features, std::shared_ptr<RGLProgram> prog, const SkColor4f &colorF) const noexcept
{
    if (features.has(RGLShader::HasFactorR))
        glUniform1f(prog->loc().factorR, colorF.fR);

    if (features.has(RGLShader::HasFactorG))
        glUniform1f(prog->loc().factorG, colorF.fG);

    if (features.has(RGLShader::HasFactorB))
        glUniform1f(prog->loc().factorB, colorF.fB);

    if (features.has(RGLShader::HasFactorA))
        glUniform1f(prog->loc().factorA, colorF.fA);
}

void RGLPainter::setDrawColorBlendFunc(CZBitset<RGLShader::Features> features) const noexcept
{
    switch (blendMode())
    {
    case RBlendMode::Src:
        glDisable(GL_BLEND);
        break;
    case RBlendMode::SrcOver:
        if (features.has(RGLShader::HasFactorA))
        {
            glEnable(GL_BLEND);
            glBlendEquation(GL_FUNC_ADD);
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        }
        else
            glDisable(GL_BLEND);
        break;
    case RBlendMode::DstIn:
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(GL_ZERO, GL_SRC_ALPHA);
        break;
    };
}

SkColor4f RGLPainter::calcDrawColorColor() const noexcept
{
    // Always converted to premultiplied alpha
    SkColor4f colorF { SkColor4f::FromColor(color()) };

    if (m_state.options.has(ColorIsPremult))
    {
        const SkScalar alpha { m_state.opacity * m_state.factor.fA };
        colorF.fR *= alpha * m_state.factor.fR;
        colorF.fG *= alpha * m_state.factor.fG;
        colorF.fB *= alpha * m_state.factor.fB;
        colorF.fA *= alpha;
    }
    else
    {
        colorF.fA *= m_state.opacity * m_state.factor.fA;
        colorF.fR *= colorF.fA * m_state.factor.fR;
        colorF.fG *= colorF.fA * m_state.factor.fG;
        colorF.fB *= colorF.fA * m_state.factor.fB;
    }

    return colorF;
}
