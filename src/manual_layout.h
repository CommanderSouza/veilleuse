#pragma once

#include "ui/controls/box.h"

// Containers whose children are all placed by hand in prepareFrame(). They must not lay their
// children out on their own: an automatic pass sizes lists and scroll views to their full
// content height, which resets their scroll position every frame, so they never scroll.
class ManualBox final : public Box {
protected:
  void doLayout(Renderer&) override {}
};

class ManualNode final : public Node {
protected:
  void doLayout(Renderer&) override {}
};
