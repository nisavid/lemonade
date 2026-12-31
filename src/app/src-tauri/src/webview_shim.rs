//! Platform-specific webview tweaks the original Electron app got "for free"
//! from Chromium that don't have a tauri.conf.json equivalent:
//!
//! 1. **External-link interception** — anchor clicks targeting `http(s)://`
//!    URLs (including inside cross-origin iframes like the marketplace) should
//!    open in the system browser instead of navigating the webview. The
//!    Electron version did this via `setWindowOpenHandler` + per-frame
//!    `executeJavaScript`. The Tauri equivalent: register a *user script*
//!    via the platform-native webview API so it runs in every frame. The
//!    script intercepts clicks; the top frame calls `window.api.openExternal`
//!    directly, child frames postMessage their hrefs up to the top frame,
//!    which routes them through `openExternal`.
//!
//! 2. **Microphone permission auto-grant** — the original transcription
//!    panel relied on Electron's `setPermissionRequestHandler` granting
//!    `media` without prompting. Per platform:
//!      - Linux (webkit2gtk): not auto-granted by wry; we connect the
//!        `permission-request` signal and allow `UserMediaPermissionRequest`,
//!        plus enable `media-stream` / `webrtc` / `mediasource` settings.
//!      - macOS (WKWebView): wry's default `WryWebViewUIDelegate` already
//!        auto-grants every media-capture request — nothing to do here.
//!      - Windows (WebView2): not auto-granted by wry (only clipboard is);
//!        we subscribe to `PermissionRequested` and allow Microphone and
//!        Camera.

use tauri::WebviewWindow;

const CLICK_INTERCEPTOR_JS: &str = r#"
(() => {
  if (window.__lemonadeExternalLinkInterceptorInstalled) return;
  window.__lemonadeExternalLinkInterceptorInstalled = true;

  const XLINK_NS = 'http://www.w3.org/1999/xlink';

  // An SVG link may carry its address only as `xlink:href`.
  const rawLinkHref = (el) => {
    if (el.hasAttribute('href')) return el.getAttribute('href');
    if (el.hasAttributeNS(XLINK_NS, 'href')) return el.getAttributeNS(XLINK_NS, 'href');
    return null;
  };

  // A link without an address is skipped, so that it cannot stand in for a
  // link around it.
  const closestLinkWithHref = (target) => {
    let el = target instanceof Element
      ? target
      : target && target.parentElement
        ? target.parentElement
        : null;
    while (el) {
      const candidate = el.closest('a, area');
      if (!candidate) return null;
      if (rawLinkHref(candidate) !== null) return candidate;
      el = candidate.parentElement;
    }
    return null;
  };

  // A web link is an absolute http or https address. The address is read as
  // written, never resolved against the page, so links into the app itself
  // stay with the app on every platform.
  const webUrl = (raw) => {
    if (!raw) return null;
    try {
      const url = new URL(raw);
      return url.protocol === 'http:' || url.protocol === 'https:' ? url.href : null;
    } catch (_) {
      return null;
    }
  };

  // Intercept link clicks in this frame. http(s) URLs are routed to the
  // top frame for delegation to window.api.openExternal.
  const onLinkActivated = (event) => {
    // Every non-primary button arrives as auxclick; only the middle one
    // follows a link.
    if (event.type === 'auxclick' && event.button !== 1) return;
    const el = closestLinkWithHref(event.target);
    if (!el) return;
    const href = webUrl(rawLinkHref(el));
    if (!href) return;
    event.preventDefault();
    event.stopPropagation();
    if (window.parent !== window) {
      // Cross/same-origin iframe -> postMessage the href up to the top frame.
      try {
        window.parent.postMessage({ __lemonadeOpenExternal: true, href }, '*');
      } catch (_) {
        // Cross-origin postMessage occasionally throws on detached frames; ignore.
      }
    } else if (window.api && typeof window.api.openExternal === 'function') {
      window.api.openExternal(href);
    } else {
      // tauriShim.ts hasn't installed window.api yet (very early click).
      // Fall back to window.open which Tauri routes through wry's default
      // new-window handler.
      window.open(href, '_blank', 'noopener,noreferrer');
    }
  };
  document.addEventListener('click', onLinkActivated, true);
  document.addEventListener('auxclick', onLinkActivated, true);

  // Top frame: receive forwarded hrefs from child frames.
  if (window.parent === window) {
    window.addEventListener('message', (event) => {
      const data = event && event.data;
      if (!data || !data.__lemonadeOpenExternal || typeof data.href !== 'string') return;
      const href = webUrl(data.href);
      if (href && window.api && typeof window.api.openExternal === 'function') {
        window.api.openExternal(href);
      }
    });
  }
})();
"#;

/// Install every platform-specific shim. Called once from `setup()` after the
/// main window has been created.
pub(crate) fn apply(window: &WebviewWindow) {
    if let Err(err) = window.with_webview(install_platform_shim) {
        log::warn!("Failed to install platform webview shim: {err}");
    }
}

// ---------- Linux (webkit2gtk) ----------

#[cfg(target_os = "linux")]
fn install_platform_shim(webview: tauri::webview::PlatformWebview) {
    use glib::object::ObjectExt;
    use webkit2gtk::{
        PermissionRequestExt, SettingsExt, UserContentInjectedFrames, UserContentManagerExt,
        UserMediaPermissionRequest, UserScript, UserScriptInjectionTime, WebViewExt,
    };

    let wv = webview.inner();

    // Enable WebRTC / getUserMedia. Off by default on webkit2gtk in Tauri.
    if let Some(settings) = wv.settings() {
        settings.set_enable_media_stream(true);
        settings.set_enable_mediasource(true);
        settings.set_enable_webrtc(true);
    }

    // Auto-grant microphone/camera permission requests.
    wv.connect_permission_request(|_wv, request| {
        if request.is::<UserMediaPermissionRequest>() {
            request.allow();
            true
        } else {
            false
        }
    });

    // Inject the click interceptor into every frame on every page load.
    if let Some(manager) = wv.user_content_manager() {
        let script = UserScript::new(
            CLICK_INTERCEPTOR_JS,
            UserContentInjectedFrames::AllFrames,
            UserScriptInjectionTime::Start,
            &[],
            &[],
        );
        manager.add_script(&script);
    }
}

// ---------- macOS (WKWebView) ----------

#[cfg(target_os = "macos")]
fn install_platform_shim(webview: tauri::webview::PlatformWebview) {
    // `WKUserScript::alloc(mtm: MainThreadMarker)` is provided by objc2's
    // `MainThreadOnly` trait. rustc 1.94+ enforces both:
    //   1. The trait must be in scope at the call site (E0599 if missing).
    //   2. The required `MainThreadMarker` argument must be supplied (E0061
    //      if missing — `alloc()` is not zero-arg even though older objc2
    //      examples appear to call it that way).
    // Tauri's webview setup hook always runs on the main thread on macOS, so
    // `MainThreadMarker::new()` will Some — `expect()` would only panic on
    // a future Tauri change that violates that assumption, in which case a
    // loud crash here is exactly what we want.
    //
    // Note: `MainThreadOnly` is re-exported at the objc2 crate root in
    // 0.6.x. Don't use `objc2::top_level_traits::MainThreadOnly` — that
    // module is `mod top_level_traits;` (private), even though one of
    // rustc's E0599 hints will sometimes suggest it.
    use objc2::{MainThreadMarker, MainThreadOnly};
    use objc2_foundation::NSString;
    use objc2_web_kit::{
        WKUserContentController, WKUserScript, WKUserScriptInjectionTime,
    };

    let mtm = MainThreadMarker::new()
        .expect("install_platform_shim must be called on the main thread");

    // SAFETY: PlatformWebview::controller() returns a non-null
    // WKUserContentController for the lifetime of the window. We only borrow
    // it briefly to call addUserScript. Wry installs its own scripts the
    // exact same way (see wry/src/wkwebview/mod.rs:780-787).
    unsafe {
        let manager: &WKUserContentController = &*webview.controller().cast();
        let alloc = WKUserScript::alloc(mtm);
        let source = NSString::from_str(CLICK_INTERCEPTOR_JS);
        let script = WKUserScript::initWithSource_injectionTime_forMainFrameOnly(
            alloc,
            &source,
            WKUserScriptInjectionTime::AtDocumentStart,
            false, // forMainFrameOnly: false → injected into every frame
        );
        manager.addUserScript(&script);
    }
    // Mic/camera permission: wry's WryWebViewUIDelegate already auto-grants
    // every WKMediaCaptureType (see wry/src/wkwebview/class/wry_web_view_ui_delegate.rs).
    // Nothing additional to do here.
}

// ---------- Windows (WebView2) ----------

#[cfg(target_os = "windows")]
fn install_platform_shim(webview: tauri::webview::PlatformWebview) {
    use webview2_com::Microsoft::Web::WebView2::Win32::{
        COREWEBVIEW2_PERMISSION_KIND, COREWEBVIEW2_PERMISSION_KIND_CAMERA,
        COREWEBVIEW2_PERMISSION_KIND_MICROPHONE, COREWEBVIEW2_PERMISSION_STATE_ALLOW,
    };
    use webview2_com::PermissionRequestedEventHandler;
    use windows::core::HSTRING;

    let controller = webview.controller();
    let core = match unsafe { controller.CoreWebView2() } {
        Ok(c) => c,
        Err(err) => {
            log::warn!("WebView2: failed to get CoreWebView2: {err}");
            return;
        }
    };

    // Auto-grant microphone + camera. Clipboard is already auto-granted by wry.
    let mut token = 0i64;
    let handler = PermissionRequestedEventHandler::create(Box::new(|_, args| {
        let Some(args) = args else { return Ok(()) };
        let mut kind = COREWEBVIEW2_PERMISSION_KIND::default();
        unsafe { args.PermissionKind(&mut kind)? };
        if kind == COREWEBVIEW2_PERMISSION_KIND_MICROPHONE
            || kind == COREWEBVIEW2_PERMISSION_KIND_CAMERA
        {
            unsafe { args.SetState(COREWEBVIEW2_PERMISSION_STATE_ALLOW)? };
        }
        Ok(())
    }));
    if let Err(err) = unsafe { core.add_PermissionRequested(&handler, &mut token) } {
        log::warn!("WebView2: add_PermissionRequested failed: {err}");
    }

    // Inject the click interceptor into every frame on every navigation.
    let js = HSTRING::from(CLICK_INTERCEPTOR_JS);
    let result =
        webview2_com::AddScriptToExecuteOnDocumentCreatedCompletedHandler::wait_for_async_operation(
            Box::new(move |handler| unsafe {
                core.AddScriptToExecuteOnDocumentCreated(&js, &handler)
                    .map_err(Into::into)
            }),
            Box::new(|e, _| e),
        );
    if let Err(err) = result {
        log::warn!("WebView2: AddScriptToExecuteOnDocumentCreated failed: {err}");
    }
}
