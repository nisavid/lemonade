//! Keeps the app's window on the app's own pages.
//!
//! `is_app_address` says what is the app's, and `decide` adds when a web
//! address opens in the browser. Tauri's navigation hook asks `decide` about
//! an address before the window goes there. The hook gets only the address, so
//! it can show a page or refuse it. The handlers in `webview_shim.rs` ask
//! `is_app_page` on Linux and Windows. Where the platform says that a person
//! asked, they pass the address to `open_asked`.
//!
//! The app embeds no frames (`frame-src 'none'`) and has one window:
//! - By wry's source, the hook is also asked about a frame's address on Linux
//!   and macOS, and can't tell it from the window's. On Windows it isn't
//!   asked. So a frame needs its own rule here, and its own microphone rule:
//!   on Linux, `webview_shim.rs` reads the window's address.
//! - A second window is covered by the hook, but needs `webview_shim::apply`.

use tauri::plugin::{Builder, TauriPlugin};
use tauri::utils::config::Config;
use tauri::{Manager, Runtime};
use url::Url;

#[derive(Debug, PartialEq)]
enum Answer {
    Show,
    OpenInBrowser,
    Refuse,
}

fn decide(url: &Url, app: &Url, person_asked: bool) -> Answer {
    if is_app_address(url, app) {
        Answer::Show
    } else if person_asked && matches!(url.scheme(), "http" | "https") {
        Answer::OpenInBrowser
    } else {
        Answer::Refuse
    }
}

/// True for an address of the app's own origin.
#[cfg_attr(target_os = "macos", allow(dead_code))]
pub(crate) fn is_app_page(address: &str, app: &Url) -> bool {
    Url::parse(address).is_ok_and(|url| is_app_address(&url, app))
}

fn is_app_address(url: &Url, app: &Url) -> bool {
    // WebKitGTK also asks before it saves a file that the app made, which has
    // a `blob:` address of the app's origin.
    if url.scheme() == "blob" {
        return Url::parse(url.path()).is_ok_and(|inner| same_origin(&inner, app));
    }
    same_origin(url, app)
}

/// `Url::origin()` can't answer this: it never equals itself for `tauri:`
/// addresses. The app's own addresses have no user name or password.
fn same_origin(url: &Url, app: &Url) -> bool {
    url.scheme() == app.scheme()
        && url.host_str() == app.host_str()
        && url.port_or_known_default() == app.port_or_known_default()
        && url.username().is_empty()
        && url.password().is_none()
}

/// Where Tauri serves the app from: the dev server under `tauri dev`,
/// otherwise the address of its own protocol on this platform.
pub(crate) fn app_url(config: &Config) -> Url {
    app_url_for(config, tauri::is_dev(), cfg!(windows))
}

fn app_url_for(config: &Config, dev: bool, windows: bool) -> Url {
    match &config.build.dev_url {
        Some(url) if dev => url.clone(),
        _ if windows => Url::parse("http://tauri.localhost").unwrap(),
        _ => Url::parse("tauri://localhost").unwrap(),
    }
}

pub(crate) fn init<R: Runtime>() -> TauriPlugin<R> {
    Builder::new("window-guard")
        .on_navigation(|webview, url| {
            let show = decide(url, &app_url(webview.config()), false) == Answer::Show;
            if !show {
                let host = url.host_str().unwrap_or_default();
                log::info!(
                    "The window stays on the app: refused {}://{host}",
                    url.scheme()
                );
            }
            show
        })
        .build()
}

/// Takes the address that a person asked for, where the platform says so.
#[cfg_attr(target_os = "macos", allow(dead_code))]
pub(crate) fn open_asked(address: &str, app: &Url) {
    let Ok(url) = Url::parse(address) else { return };
    if decide(&url, app, true) == Answer::OpenInBrowser {
        if let Err(err) = tauri_plugin_opener::open_url(&url, None::<&str>) {
            log::warn!("Failed to open a link in the system browser: {err}");
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const PACKAGED: &str = "tauri://localhost";
    const PACKAGED_WINDOWS: &str = "http://tauri.localhost";
    const DEV: &str = "http://localhost:9123";

    fn answer(url: &str, app: &str, person_asked: bool) -> Answer {
        decide(
            &Url::parse(url).unwrap(),
            &Url::parse(app).unwrap(),
            person_asked,
        )
    }

    #[test]
    fn shows_the_apps_own_pages() {
        for (url, app) in [
            ("tauri://localhost", PACKAGED),
            ("tauri://localhost/index.html?x=1#/chat", PACKAGED),
            ("http://tauri.localhost/#/chat", PACKAGED_WINDOWS),
            ("http://localhost:9123/#/chat", DEV),
        ] {
            assert_eq!(answer(url, app, false), Answer::Show, "{url}");
            assert_eq!(answer(url, app, true), Answer::Show, "{url}");
        }
    }

    #[test]
    fn allows_only_blob_addresses_of_the_apps_own_origin() {
        for (url, app, expected) in [
            ("blob:tauri://localhost/0f3a", PACKAGED, Answer::Show),
            ("blob:http://localhost:9123/0f3a", DEV, Answer::Show),
            ("blob:https://example.com/0f3a", PACKAGED, Answer::Refuse),
            ("blob:null/0f3a", PACKAGED, Answer::Refuse),
            (
                "blob:http://user@tauri.localhost/0f3a",
                PACKAGED_WINDOWS,
                Answer::Refuse,
            ),
        ] {
            assert_eq!(answer(url, app, false), expected, "{url}");
        }
    }

    #[test]
    fn opens_a_web_address_in_the_browser_only_when_a_person_asked() {
        for (url, app) in [
            ("https://example.com/page", PACKAGED),
            ("http://example.com/page", PACKAGED_WINDOWS),
            ("http://localhost:9123", PACKAGED),
            ("http://localhost:13305", DEV),
            ("https://localhost:9123", DEV),
            ("http://tauri.localhost.example.com", PACKAGED_WINDOWS),
            ("http://tauri.localhost@example.com", PACKAGED_WINDOWS),
        ] {
            assert_eq!(answer(url, app, false), Answer::Refuse, "{url}");
            assert_eq!(answer(url, app, true), Answer::OpenInBrowser, "{url}");
        }
    }

    #[test]
    fn refuses_every_other_address_even_when_a_person_asked() {
        for url in [
            "about:blank",
            "data:text/html,page",
            "file:///tmp/page.html",
            "javascript:void(0)",
            "mailto:someone@example.com",
            "lemonade://open",
            "tauri://example.com",
        ] {
            assert_eq!(answer(url, PACKAGED, false), Answer::Refuse, "{url}");
            assert_eq!(answer(url, PACKAGED, true), Answer::Refuse, "{url}");
        }
    }

    #[test]
    fn an_address_with_a_user_name_or_password_is_not_the_apps() {
        for (url, app) in [
            ("http://user@tauri.localhost/", PACKAGED_WINDOWS),
            ("http://:word@tauri.localhost/", PACKAGED_WINDOWS),
            ("tauri://user@localhost/", PACKAGED),
            ("http://user@localhost:9123/", DEV),
        ] {
            assert_eq!(answer(url, app, false), Answer::Refuse, "{url}");
        }
    }

    #[test]
    fn an_app_page_has_an_address_of_the_apps_own_origin() {
        let app = Url::parse(PACKAGED).unwrap();
        assert!(is_app_page("tauri://localhost/#/chat", &app));
        for address in ["https://example.com", "http://[", "localhost", ""] {
            assert!(!is_app_page(address, &app), "{address}");
        }
    }

    #[test]
    fn the_dev_server_is_the_app_only_under_tauri_dev() {
        let config: Config = serde_json::from_str(include_str!("../tauri.conf.json")).unwrap();
        for (dev, windows, expected) in [
            (true, false, "http://localhost:9123/"),
            (true, true, "http://localhost:9123/"),
            (false, false, "tauri://localhost"),
            (false, true, "http://tauri.localhost/"),
        ] {
            assert_eq!(app_url_for(&config, dev, windows).as_str(), expected);
        }
    }
}
