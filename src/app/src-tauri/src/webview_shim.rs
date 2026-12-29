//! Platform-specific webview tweaks the original Electron app got "for free"
//! from Chromium that don't have a tauri.conf.json equivalent:
//!
//! 1. **External-link interception** — anchor clicks targeting `http(s)://`
//!    URLs (including inside cross-origin iframes) should
//!    open in the system browser instead of navigating the webview. The
//!    Electron version did this via `setWindowOpenHandler` + per-frame
//!    `executeJavaScript`. The Tauri equivalent: register a *user script*
//!    via the platform-native webview API so it runs in every frame. The
//!    script intercepts clicks; the top frame calls `window.api.openExternal`
//!    directly, child frames postMessage their hrefs up to the top frame,
//!    which routes them through `openExternal`.
//!
//! 2. **Microphone and camera for the app's own page** — the original
//!    transcription panel relied on Electron's `setPermissionRequestHandler`
//!    granting `media` without prompting. Per platform:
//!      - Linux (webkit2gtk): not auto-granted by wry; we connect the
//!        `permission-request` signal and answer `UserMediaPermissionRequest`,
//!        plus enable `media-stream` / `webrtc` / `mediasource` settings.
//!      - macOS (WKWebView): wry's default `WryWebViewUIDelegate` already
//!        auto-grants every media-capture request. `window_guard.rs` keeps
//!        other pages out of the window.
//!      - Windows (WebView2): not auto-granted by wry;
//!        we subscribe to `PermissionRequested` and answer for Microphone and
//!        Camera.
//!
//! 3. **Links that a person opens past the click script** (Linux and Windows)
//!    — from the context menu, for example. `window_guard.rs` keeps the page
//!    out of the app, and the handlers here open it in the system browser.
//!
//! 4. **The app's own pages only** (Linux and Windows) — a handler here checks
//!    the page's address with `window_guard.rs`.

use tauri::{Manager, WebviewWindow};
use url::Url;

use crate::window_guard;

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
    let app = window_guard::app_url(window.config());
    if let Err(err) = window.with_webview(move |webview| install_platform_shim(webview, app)) {
        log::warn!("Failed to install platform webview shim: {err}");
    }
}

// ---------- Linux (webkit2gtk) ----------

#[cfg(target_os = "linux")]
fn install_platform_shim(webview: tauri::webview::PlatformWebview, app: Url) {
    use glib::object::{Cast, ObjectExt};
    use std::{cell::Cell, rc::Rc};
    use webkit2gtk::{
        AuthenticationRequestExt, ContextMenuAction, ContextMenuExt, ContextMenuItemExt, LoadEvent,
        PermissionRequestExt, PolicyDecisionExt, ResponsePolicyDecision, ResponsePolicyDecisionExt,
        SettingsExt, URIRequestExt, UserContentInjectedFrames, UserContentManagerExt,
        UserMediaPermissionRequest, UserScript, UserScriptInjectionTime, WebViewExt,
    };

    let wv = webview.inner();

    // Enable WebRTC / getUserMedia. Off by default on webkit2gtk in Tauri.
    if let Some(settings) = wv.settings() {
        settings.set_enable_media_stream(true);
        settings.set_enable_mediasource(true);
        settings.set_enable_webrtc(true);
        settings.set_javascript_can_open_windows_automatically(false);
    }

    // Grant microphone/camera requests of the app's own page. The request
    // itself doesn't name an origin.
    let own = app.clone();
    wv.connect_permission_request(move |wv, request| {
        if request.is::<UserMediaPermissionRequest>() {
            let page = wv.uri().unwrap_or_default();
            if window_guard::is_app_page(&page, &own) {
                request.allow();
            } else {
                request.deny();
            }
            true
        } else {
            false
        }
    });

    // Only the app's own pages go on. WebKit asks this when it has a response
    // and hasn't shown anything of it yet. Kept beside the navigation hook on
    // purpose; both must agree.
    let own = app.clone();
    wv.connect_decide_policy(move |_wv, decision, _type| {
        let Some(response) = decision.downcast_ref::<ResponsePolicyDecision>() else {
            return false;
        };
        let page = response.request().and_then(|request| request.uri());
        if !response.is_main_frame_main_resource()
            || window_guard::is_app_page(&page.unwrap_or_default(), &own)
        {
            return false;
        }
        decision.ignore();
        true
    });

    // While the window loads, only a proxy can ask a person to sign in. Don't
    // narrow this by `wv.uri()`: it isn't settled at that moment.
    wv.connect_authenticate(|wv, request| {
        if request.is_for_proxy() || !wv.is_loading() {
            return false;
        }
        request.cancel();
        true
    });

    // When a load that isn't the app's own page fails, the app stays in the
    // window or is loaded again. The app's own page is never redirected, and a
    // `blob:` address isn't the page.
    let redirected = Rc::new(Cell::new(false));
    let seen = redirected.clone();
    wv.connect_load_changed(move |_wv, event| match event {
        LoadEvent::Started | LoadEvent::Finished => seen.set(false),
        LoadEvent::Redirected => seen.set(true),
        _ => {}
    });
    let own = app.clone();
    wv.connect_load_failed(move |wv, event, address, _err| {
        let page = !address.starts_with("blob:") && window_guard::is_app_page(address, &own);
        if page && !redirected.get() {
            return false;
        }
        if event == LoadEvent::Committed {
            wv.load_uri(own.as_str());
        }
        true
    });

    // A new window never opens in the app. WebKit reports only the ones that a
    // person asked for, given the setting above.
    wv.connect_create(move |_wv, action| {
        if let Some(uri) = action.request().and_then(|request| request.uri()) {
            window_guard::open_asked(&uri, &app);
        }
        None
    });

    // "Open Link" targets this window, and WebKit doesn't report it as a
    // person's request. "Open Link in New Window" covers web links.
    wv.connect_context_menu(|_wv, menu, _event, _hit| {
        for item in menu.items() {
            if item.stock_action() == ContextMenuAction::OpenLink {
                menu.remove(&item);
            }
        }
        false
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
fn install_platform_shim(webview: tauri::webview::PlatformWebview, _app: Url) {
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
fn install_platform_shim(webview: tauri::webview::PlatformWebview, app: Url) {
    use webview2_com::Microsoft::Web::WebView2::Win32::{
        COREWEBVIEW2_PERMISSION_KIND, COREWEBVIEW2_PERMISSION_KIND_CAMERA,
        COREWEBVIEW2_PERMISSION_KIND_MICROPHONE, COREWEBVIEW2_PERMISSION_STATE_ALLOW,
        COREWEBVIEW2_PERMISSION_STATE_DENY,
    };
    use webview2_com::{
        take_pwstr, NavigationStartingEventHandler, NewWindowRequestedEventHandler,
        PermissionRequestedEventHandler,
    };
    use windows::core::{BOOL, HSTRING, PWSTR};

    let controller = webview.controller();
    let core = match unsafe { controller.CoreWebView2() } {
        Ok(c) => c,
        Err(err) => {
            log::warn!("WebView2: failed to get CoreWebView2: {err}");
            return;
        }
    };

    // Grant microphone + camera to the app's own origin only.
    let mut token = 0i64;
    let own = app.clone();
    let handler = PermissionRequestedEventHandler::create(Box::new(move |_, args| {
        let Some(args) = args else { return Ok(()) };
        let mut kind = COREWEBVIEW2_PERMISSION_KIND::default();
        unsafe { args.PermissionKind(&mut kind)? };
        if kind == COREWEBVIEW2_PERMISSION_KIND_MICROPHONE
            || kind == COREWEBVIEW2_PERMISSION_KIND_CAMERA
        {
            let mut uri = PWSTR::null();
            unsafe { args.Uri(&mut uri)? };
            let state = if window_guard::is_app_page(&take_pwstr(uri), &own) {
                COREWEBVIEW2_PERMISSION_STATE_ALLOW
            } else {
                COREWEBVIEW2_PERMISSION_STATE_DENY
            };
            unsafe { args.SetState(state)? };
        }
        Ok(())
    }));
    if let Err(err) = unsafe { core.add_PermissionRequested(&handler, &mut token) } {
        log::warn!("WebView2: add_PermissionRequested failed: {err}");
    }

    // Only the app's own pages go on. An http or https address opens in the
    // system browser when a person asked for it. wry's own handler denies
    // every new window.
    let own = app.clone();
    let handler = NavigationStartingEventHandler::create(Box::new(move |_, args| {
        let Some(args) = args else { return Ok(()) };
        let (mut asked, mut uri) = (BOOL::default(), PWSTR::null());
        unsafe {
            args.IsUserInitiated(&mut asked)?;
            args.Uri(&mut uri)?;
        }
        let uri = take_pwstr(uri);
        if !window_guard::is_app_page(&uri, &own) {
            unsafe { args.SetCancel(true)? };
        }
        if asked.as_bool() {
            window_guard::open_asked(&uri, &own);
        }
        Ok(())
    }));
    if let Err(err) = unsafe { core.add_NavigationStarting(&handler, &mut token) } {
        log::warn!("WebView2: add_NavigationStarting failed: {err}");
    }
    let handler = NewWindowRequestedEventHandler::create(Box::new(move |_, args| {
        let Some(args) = args else { return Ok(()) };
        let (mut asked, mut uri) = (BOOL::default(), PWSTR::null());
        unsafe {
            args.IsUserInitiated(&mut asked)?;
            args.Uri(&mut uri)?;
        }
        let uri = take_pwstr(uri);
        if asked.as_bool() {
            window_guard::open_asked(&uri, &app);
        }
        Ok(())
    }));
    if let Err(err) = unsafe { core.add_NewWindowRequested(&handler, &mut token) } {
        log::warn!("WebView2: add_NewWindowRequested failed: {err}");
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
