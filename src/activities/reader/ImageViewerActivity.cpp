#include "ImageViewerActivity.h"

#include <CrossPointSettings.h>
#include <Epub/converters/ImageDecoderFactory.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>

#include <algorithm>
#include <cstdio>

#include "ReaderUtils.h"
#include "fontIds.h"

namespace {

// How far a small image may be enlarged, as the page zooms images with its text.
constexpr float kMaxZoom = 3.0f;
// The other orientation is taken only when it shows the image this much bigger (by area), so a
// near-square image does not turn the device for nothing.
constexpr float kTurnGain = 1.1f;
// Separate pixel cache for the viewer's size (ImageBlock::setCacheTag).
constexpr const char* kCacheTag = "v";

using ReaderUtils::oneBitImagePanel;

bool isPortrait(const GfxRenderer::Orientation o) {
  return o == GfxRenderer::Portrait || o == GfxRenderer::PortraitInverted;
}

GfxRenderer::Orientation turned180(const GfxRenderer::Orientation o) {
  switch (o) {
    case GfxRenderer::Portrait:
      return GfxRenderer::PortraitInverted;
    case GfxRenderer::PortraitInverted:
      return GfxRenderer::Portrait;
    case GfxRenderer::LandscapeClockwise:
      return GfxRenderer::LandscapeCounterClockwise;
    default:
      return GfxRenderer::LandscapeClockwise;
  }
}

}  // namespace

ImageViewerActivity::ImageViewerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                         std::vector<ViewerImage> images, const int startIndex)
    : Activity("ImageViewer", renderer, mappedInput), images_(std::move(images)) {
  index_ = images_.empty() ? 0 : std::clamp(startIndex, 0, static_cast<int>(images_.size()) - 1);
}

void ImageViewerActivity::onEnter() {
  Activity::onEnter();
  readerOrientation_ = renderer.getOrientation();
  if (images_.empty()) {
    finish();
    return;
  }
  layoutCurrent();
  requestUpdate();
}

void ImageViewerActivity::onExit() {
  block_.reset();
  ImageBlock::releaseRenderCache();
  renderer.setOrientation(readerOrientation_);
  Activity::onExit();
}

ImageViewerActivity::Fit ImageViewerActivity::fitFor(const GfxRenderer::Orientation orientation) {
  renderer.setOrientation(orientation);
  int top = 0, right = 0, bottom = 0, left = 0;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int availW = renderer.getScreenWidth() - left - right;
  const int availH = renderer.getScreenHeight() - top - bottom;
  Fit fit;
  if (availW <= 0 || availH <= 0 || sourceWidth_ <= 0 || sourceHeight_ <= 0) return fit;
  const float scale =
      std::min({static_cast<float>(availW) / sourceWidth_, static_cast<float>(availH) / sourceHeight_, kMaxZoom});
  fit.width = std::clamp(static_cast<int>(sourceWidth_ * scale + 0.5f), 1, availW);
  fit.height = std::clamp(static_cast<int>(sourceHeight_ * scale + 0.5f), 1, availH);
  fit.x = left + (availW - fit.width) / 2;
  fit.y = top + (availH - fit.height) / 2;
  return fit;
}

void ImageViewerActivity::layoutCurrent() {
  const ViewerImage& image = images_[index_];
  sourceWidth_ = image.pageWidth;
  sourceHeight_ = image.pageHeight;
  ImageDimensions dims{};
  if (ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(image.path)) {
    if (decoder->getDimensions(image.path, dims) && dims.width > 0 && dims.height > 0) {
      sourceWidth_ = dims.width;
      sourceHeight_ = dims.height;
    }
  }
  // The reading orientation, or the one across it when that shows the image clearly bigger. Turning
  // from portrait goes clockwise; Up/Down turns the view round if the device is held the other way.
  const GfxRenderer::Orientation across =
      isPortrait(readerOrientation_) ? GfxRenderer::LandscapeClockwise : GfxRenderer::Portrait;
  const Fit acrossFit = fitFor(across);
  const Fit readingFit = fitFor(readerOrientation_);
  const float readingArea = static_cast<float>(readingFit.width) * readingFit.height;
  const float acrossArea = static_cast<float>(acrossFit.width) * acrossFit.height;
  orientation_ = acrossArea > readingArea * kTurnGain ? across : readerOrientation_;
  fit_ = fitFor(orientation_);
  block_.reset();
  SdDebugLog::log("IMV", "image %d/%u src=%dx%d fit=%dx%d orient=%d reader=%d %s", index_ + 1,
                  static_cast<unsigned>(images_.size()), sourceWidth_, sourceHeight_, fit_.width, fit_.height,
                  static_cast<int>(orientation_), static_cast<int>(readerOrientation_), image.path.c_str());
}

void ImageViewerActivity::step(const int delta) {
  const int count = static_cast<int>(images_.size());
  if (count < 2) return;
  index_ = (index_ + delta + count) % count;
  layoutCurrent();
  requestUpdate();
}

void ImageViewerActivity::loop() {
  using Button = MappedInputManager::Button;
  if (!armed_) {
    int x = 0, y = 0;
    const bool held = mappedInput.isPressed(Button::Back) || mappedInput.isPressed(Button::Confirm) ||
                      mappedInput.isPressed(Button::Left) || mappedInput.isPressed(Button::Right) ||
                      mappedInput.isPressed(Button::Up) || mappedInput.isPressed(Button::Down) ||
                      (mappedInput.hasTouch() && mappedInput.isScreenTouchHeld(x, y));
    if (!held) armed_ = true;
    return;
  }

  int tapX = 0, tapY = 0;
  if (mappedInput.wasReleased(Button::Back) || mappedInput.wasReleased(Button::Confirm) ||
      mappedInput.wasBackGesture() || mappedInput.wasScreenTapped(tapX, tapY)) {
    finish();
    return;
  }
  if (mappedInput.wasReleased(Button::Right)) {
    step(1);
    return;
  }
  if (mappedInput.wasReleased(Button::Left)) {
    step(-1);
    return;
  }
  if (mappedInput.wasReleased(Button::Up) || mappedInput.wasReleased(Button::Down)) {
    orientation_ = turned180(orientation_);
    fit_ = fitFor(orientation_);
    requestUpdate();
    return;
  }
  if (mappedInput.hasTouch()) {
    switch (mappedInput.wasSwipe()) {
      case MappedInputManager::SwipeDir::Left:
        step(1);
        return;
      case MappedInputManager::SwipeDir::Up:
      case MappedInputManager::SwipeDir::Down:
        orientation_ = turned180(orientation_);
        fit_ = fitFor(orientation_);
        requestUpdate();
        return;
      default:
        break;
    }
  }
}

void ImageViewerActivity::drawThunk(void* ctx) {
  auto* self = static_cast<ImageViewerActivity*>(ctx);
  if (self->block_) self->block_->render(self->renderer, self->fit_.x, self->fit_.y);
}

void ImageViewerActivity::render(RenderLock&&) {
  struct PxcSlotGuard {
    ~PxcSlotGuard() { ImageBlock::releaseRenderCache(); }
  } pxcSlotGuard;
  renderer.setOrientation(orientation_);
  renderer.clearScreen();
  if (images_.empty() || fit_.width <= 0 || fit_.height <= 0) {
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    return;
  }

  // The reader's image settings, so the viewer draws the image as the page does.
  renderer.setImageDitherMode(SETTINGS.imageDither);
  renderer.setImageToneGamma(static_cast<uint8_t>(SETTINGS.imageToneGammaX100()));
  const uint8_t aaMode = SETTINGS.getReaderTextAntiAliasing();
  const bool bwImages = SETTINGS.imageRendering == CrossPointSettings::IMAGES_DISPLAY_BW;
  // EEGO A4 with Images = Gray: the panel's 4-gray image waveform (see absoluteGrayImagePage).
  const bool absolute = ReaderUtils::absoluteGrayImagePage(renderer, /*hasLargeImage=*/true);
  const bool oneBit =
      !absolute && (oneBitImagePanel(renderer) || aaMode == CrossPointSettings::TEXT_AA_OFF || bwImages);
  renderer.setOneBitImages(oneBit);

  const ViewerImage& image = images_[index_];
  if (!block_) {
    block_ = makeUniqueNoThrow<ImageBlock>(image.path, image.srcPath, static_cast<int16_t>(fit_.width),
                                           static_cast<int16_t>(fit_.height));
    if (!block_) {
      LOG_ERR("IMV", "OOM: ImageBlock");
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
      return;
    }
    block_->setCacheTag(kCacheTag);
  }
  const auto drawScreen = [&]() {
    block_->render(renderer, fit_.x, fit_.y);
    drawCounter();
  };
  drawScreen();

  if (absolute) {
    const unsigned long start = millis();
    // Absolute planes carry the whole screen, the counter included.
    const bool painted = renderer.displayGrayscaleBase(renderer.imageGrayMode());
    if (painted) {
      for (const auto plane : {GfxRenderer::GRAYSCALE_LSB, GfxRenderer::GRAYSCALE_MSB}) {
        renderer.clearScreen(0xFF);
        renderer.setRenderMode(plane);
        drawScreen();
        if (plane == GfxRenderer::GRAYSCALE_LSB) {
          renderer.copyGrayscaleLsbBuffers();
        } else {
          renderer.copyGrayscaleMsbBuffers();
        }
      }
      renderer.displayGrayBuffer();
      renderer.setRenderMode(GfxRenderer::BW);
      renderer.clearScreen();
      drawScreen();
    } else {
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
    SdDebugLog::log("IMV", "gray=absolute ok=%d ms=%lu", painted ? 1 : 0, millis() - start);
    return;
  }

  // A HALF base sets the particles too firmly for the gray planes that follow (presentVerticalPage).
  renderer.displayBuffer(oneBit ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);
  if (!oneBit) ReaderUtils::paintGrayPlanes(renderer, &ImageViewerActivity::drawThunk, this);
}

void ImageViewerActivity::drawCounter() const {
  if (images_.size() > 1) {
    char label[16];
    snprintf(label, sizeof(label), "%d/%u", index_ + 1, static_cast<unsigned>(images_.size()));
    int top = 0, right = 0, bottom = 0, left = 0;
    renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
    const int w = renderer.getTextWidth(UI_10_FONT_ID, label);
    const int x = renderer.getScreenWidth() - right - w - 4;
    const int y = top + 2;
    // A white plate, so the number reads over a dark image.
    renderer.fillRect(x - 3, y, w + 6, renderer.getLineHeight(UI_10_FONT_ID) + 2, false);
    renderer.drawText(UI_10_FONT_ID, x, y, label, true);
  }
}
