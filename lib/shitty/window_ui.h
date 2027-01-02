/*
 * Copyright (C) 2026 Shitty team
 * MIT licensed
 * See the file LICENSE.MIT for the full license.
 */

#pragma once

namespace stl {
    class ObjPool;
}

struct Composer;

namespace plt {
    struct PointerButtonInput;
}

// Pool-owned native UI. Cocoa receives clicks through its NSViews.
// In-window chrome may claim clicks before they reach the PTY.
struct WindowUi {
    virtual bool pointerButton(const plt::PointerButtonInput&) {
        return false;
    }
    virtual void stop() {
    }
};

void createWindowUi(stl::ObjPool& owner, Composer& composer);
