#import <AppKit/AppKit.h>

#include <slint.h>
#include <cstdio>

// Compiled without ARC: Slint's appkit_view() converts void* to NSView*
// without a bridge, which ARC rejects in the caller.
void* NeoSlintAppKitViewRaw(slint::Window* window) {
  if (!window) {
    return nullptr;
  }
  return window->appkit_view();
}

static NSWindow* NeoSlintNativeWindow(slint::Window* window) {
  if (!window) {
    return nil;
  }
  NSView* view = window->appkit_view();
  if (!view) {
    return nil;
  }
  return [view window];
}

// Keeps the native titlebar solid and dark even when the Slint scene itself
// uses a transparent background (needed for the native video surface).
bool NeoSlintConfigureWindow(slint::Window* window, bool dark, bool resizable) {
  NSWindow* native = NeoSlintNativeWindow(window);
  if (!native) {
    return false;
  }
  native.titlebarAppearsTransparent = NO;
  native.titleVisibility = NSWindowTitleVisible;
  if ((native.styleMask & NSWindowStyleMaskFullSizeContentView) != 0) {
    native.styleMask &= ~NSWindowStyleMaskFullSizeContentView;
  }
  if (dark) {
    if (@available(macOS 10.14, *)) {
      native.appearance =
          [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    }
    native.backgroundColor =
        [NSColor colorWithSRGBRed:0.039 green:0.055 blue:0.078 alpha:1.0];
  }
  // Slint/Winit pins contentMinSize/contentMaxSize to the initial logical
  // size. Clear those constraints for windows that must follow resize and
  // native fullscreen, and keep the green fullscreen button available.
  if (resizable) {
    if ((native.styleMask & NSWindowStyleMaskResizable) == 0) {
      native.styleMask |= NSWindowStyleMaskResizable;
    }
    native.contentMinSize = NSMakeSize(0.0, 0.0);
    native.contentMaxSize = NSMakeSize(CGFLOAT_MAX, CGFLOAT_MAX);
    native.minSize = NSMakeSize(0.0, 0.0);
    native.maxSize = NSMakeSize(CGFLOAT_MAX, CGFLOAT_MAX);
    native.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
  }
  native.opaque = YES;
  native.hasShadow = YES;
  if (@available(macOS 11.0, *)) {
    native.titlebarSeparatorStyle = NSTitlebarSeparatorStyleLine;
  }
  return true;
}

void NeoSlintFocusWindow(slint::Window* window) {
  NSWindow* native = NeoSlintNativeWindow(window);
  if (!native) {
    return;
  }
  [native makeKeyAndOrderFront:nil];
}

bool NeoSlintWindowIsActive(slint::Window* window) {
  NSWindow* native = NeoSlintNativeWindow(window);
  return native != nil && [native isKeyWindow];
}
