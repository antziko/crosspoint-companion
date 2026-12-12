#pragma once

#include <Epub/blocks/ImageBlock.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "activities/Activity.h"

// One book image as the reader's page holds it: the extracted file, its source in the book (empty
// once extracted), and the size the page drew it at (the fallback when the file has no readable
// header).
struct ViewerImage {
  std::string path;
  std::string srcPath;
  int16_t pageWidth = 0;
  int16_t pageHeight = 0;
};

// A page's images one at a time, as large as the panel allows: no margins, no status bar, turned
// to whichever orientation shows the image bigger. Left/Right (or a swipe) steps through the
// page's images, Up/Down turns the view 180 degrees, Back / Confirm / a tap closes. The reader's
// orientation is put back on exit.
class ImageViewerActivity final : public Activity {
 public:
  ImageViewerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::vector<ViewerImage> images,
                      int startIndex);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  struct Fit {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
  };
  // Lays the current image out for `orientation`, leaving the renderer in it.
  Fit fitFor(GfxRenderer::Orientation orientation);
  // Picks the orientation for the current image and lays it out.
  void layoutCurrent();
  void step(int delta);
  static void drawThunk(void* ctx);
  void drawCounter() const;  // "n/total" in the top corner, when there is more than one image

  std::vector<ViewerImage> images_;
  int index_ = 0;
  GfxRenderer::Orientation readerOrientation_ = GfxRenderer::Portrait;
  GfxRenderer::Orientation orientation_ = GfxRenderer::Portrait;
  // The current image's own size, read from its header once per image.
  int sourceWidth_ = 0;
  int sourceHeight_ = 0;
  Fit fit_;
  // The block being drawn: one object across the B/W pass and every gray band, so a failed decode
  // is not retried on each.
  std::unique_ptr<ImageBlock> block_;
  // Input is ignored until every button and the screen are let go: the press that opened the
  // viewer must not also close it.
  bool armed_ = false;
};
