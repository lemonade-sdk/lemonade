use authenticator::Pin;
#[cfg(not(target_os = "windows"))]
use authenticator::{
    authenticatorservice::{AuthenticatorService, RegisterArgs, SignArgs},
    crypto::{COSEAlgorithm, COSEKeyType},
    ctap2::server::{
        AuthenticationExtensionsClientInputs, PublicKeyCredentialDescriptor,
        PublicKeyCredentialParameters, PublicKeyCredentialUserEntity, RelyingParty,
        ResidentKeyRequirement, Transport, UserVerificationRequirement,
    },
    statecallback::StateCallback,
    StatusPinUv, StatusUpdate,
};
use base64::{engine::general_purpose::URL_SAFE_NO_PAD, Engine};
use serde::Deserialize;
use serde_json::{json, Value};
#[cfg(not(target_os = "windows"))]
use sha2::{Digest, Sha256};
use std::sync::{
    atomic::{AtomicBool, Ordering},
    mpsc::Sender,
    Mutex, MutexGuard,
};
#[cfg(not(target_os = "windows"))]
use std::sync::{mpsc::channel, Arc};
#[cfg(not(target_os = "windows"))]
use std::time::{Duration, Instant};
use tauri::{Emitter, Manager};

use crate::commands::MAIN_WINDOW_LABEL;

#[cfg(target_os = "windows")]
#[path = "nexus_passkey_windows.rs"]
mod windows_passkey;

pub(crate) const PASSKEY_TIMEOUT_MS: u32 = 60_000;
/// Authenticator data flags: user present (bit 0) and user verified (bit 2).
pub(crate) const USER_PRESENT_AND_VERIFIED: u8 = 0b0000_0101;
pub(crate) const STATUS_EVENT: &str = "nexus:passkey-status";
/// WebAuthn `rp.name`, shown by the authenticator while it asks for consent.
pub(crate) const RP_NAME: &str = "Lemonade Nexus";
/// Length of one P-256 public key coordinate.
pub(crate) const P256_COORDINATE_LEN: usize = 32;
const CLIENT_DATA_TYPE_CREATE: &str = "webauthn.create";
const CLIENT_DATA_TYPE_GET: &str = "webauthn.get";
/// An RP id is a DNS name.
const MAX_RP_ID_LEN: usize = 253;
const MIN_CHALLENGE_LEN: usize = 16;
const MAX_CHALLENGE_LEN: usize = 1024;
/// CTAP2 PIN bounds (UTF-8 bytes).
const PIN_MIN_BYTES: usize = 4;
const PIN_MAX_BYTES: usize = 63;
#[cfg(not(target_os = "windows"))]
const POLL_INTERVAL: Duration = Duration::from_millis(200);
/// How long after the authenticator's own timeout the worker still waits for its result.
#[cfg(not(target_os = "windows"))]
const RESULT_GRACE: Duration = Duration::from_secs(5);

/// Errors returned to the webview from either platform's passkey path.
pub(crate) mod error {
    pub const INVALID_RP_ID: &str = "Invalid passkey domain";
    pub const INVALID_CHALLENGE: &str = "Invalid passkey challenge";
    pub const INVALID_CREDENTIAL_ID: &str = "Invalid credential ID";
    pub const ENCODE_CLIENT_DATA: &str = "Cannot encode passkey challenge";
    pub const REGISTRATION_FAILED: &str = "Passkey registration failed or was cancelled";
    pub const VERIFICATION_FAILED: &str = "Passkey verification failed or was cancelled";
    pub const USER_VERIFICATION_REQUIRED: &str = "User verification is required";
    pub const CANCELLED_OR_TIMED_OUT: &str = "Passkey operation cancelled or timed out";
    pub const MAIN_WINDOW_ONLY: &str = "Passkeys are available in the main window only";
    pub const INVALID_WINDOW: &str = "Invalid window";
    #[cfg(target_os = "windows")]
    pub const NO_WINDOW_HANDLE: &str = "Cannot find the passkey window";
    pub const ALREADY_RUNNING: &str = "Another passkey operation is running";
    pub const OPERATION_FAILED: &str = "Passkey operation failed";
    pub const PIN_SERVICE_UNAVAILABLE: &str = "Passkey service unavailable";
    pub const NO_PIN_REQUESTED: &str = "No PIN requested";
    pub const PIN_REQUEST_EXPIRED: &str = "Passkey request expired";
}

/// Errors of the CTAP2 (FIDO2 USB) path.
#[cfg(not(target_os = "windows"))]
mod ctap_error {
    pub const SERVICE_UNAVAILABLE: &str = "Cannot start the security key service";
    pub const NO_CREDENTIAL: &str = "Security key returned no credential";
    pub const NOT_P256: &str = "Security key did not create a P-256 credential";
    pub const CANNOT_START: &str = "Cannot start passkey verification";
    pub const KEY_DISCONNECTED: &str = "Security key disconnected";
}

fn pin_length_error() -> String {
    format!("Enter a PIN between {PIN_MIN_BYTES} and {PIN_MAX_BYTES} bytes")
}

/// What the person must do next. Sent to the webview as STATUS_EVENT while an operation runs.
pub(crate) enum PasskeyPrompt {
    #[cfg(not(target_os = "windows"))]
    TouchKey,
    #[cfg(not(target_os = "windows"))]
    EnterPin,
    #[cfg(not(target_os = "windows"))]
    IncorrectPin(Option<u8>),
    #[cfg(not(target_os = "windows"))]
    VerificationFailed,
    #[cfg(not(target_os = "windows"))]
    VerificationUnavailable,
    #[cfg(target_os = "windows")]
    WindowsDialog,
}

impl PasskeyPrompt {
    fn message(&self) -> String {
        match self {
            #[cfg(not(target_os = "windows"))]
            Self::TouchKey => "Touch your FIDO2 security key.".to_string(),
            #[cfg(not(target_os = "windows"))]
            Self::EnterPin => "Enter your security key PIN.".to_string(),
            #[cfg(not(target_os = "windows"))]
            Self::IncorrectPin(attempts) => {
                let remaining = attempts.map(|n| format!("{n} attempts remaining.")).unwrap_or_default();
                format!("Incorrect PIN. {remaining}")
            }
            #[cfg(not(target_os = "windows"))]
            Self::VerificationFailed => "Verification failed. Touch your key again.".to_string(),
            #[cfg(not(target_os = "windows"))]
            Self::VerificationUnavailable => {
                "Security key verification is unavailable. Check that the key has a PIN and is not blocked.".to_string()
            }
            #[cfg(target_os = "windows")]
            Self::WindowsDialog => "Complete verification in the Windows passkey dialog.".to_string(),
        }
    }

    fn needs_pin(&self) -> bool {
        #[cfg(not(target_os = "windows"))]
        {
            matches!(self, Self::EnterPin | Self::IncorrectPin(_))
        }
        #[cfg(target_os = "windows")]
        {
            false
        }
    }
}

pub(crate) fn emit_prompt(app: &tauri::AppHandle, prompt: PasskeyPrompt) {
    let _ = app.emit_to(
        MAIN_WINDOW_LABEL,
        STATUS_EVENT,
        json!({"message": prompt.message(), "needs_pin": prompt.needs_pin()}),
    );
}

/// A poisoned lock still holds a usable slot: the panicking thread owned no invariant here.
pub(crate) fn lock_slot<T>(mutex: &Mutex<T>) -> MutexGuard<'_, T> {
    mutex.lock().unwrap_or_else(|e| e.into_inner())
}

#[derive(Default)]
pub struct PasskeyState {
    running: AtomicBool,
    cancelled: AtomicBool,
    pin: Mutex<Option<Sender<Pin>>>,
    #[cfg(target_os = "windows")]
    cancellation: Mutex<Option<windows::core::GUID>>,
}

#[derive(Deserialize)]
pub struct PasskeyOptions {
    challenge: String,
    rp_id: String,
    user_id: String,
    credential_id: String,
    device_name: String,
    registration: bool,
}

fn check_options(options: &PasskeyOptions) -> Result<Vec<u8>, String> {
    let rp = &options.rp_id;
    if rp.is_empty()
        || rp.len() > MAX_RP_ID_LEN
        || !rp
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'.' || b == b'-')
    {
        return Err(error::INVALID_RP_ID.into());
    }
    let challenge = URL_SAFE_NO_PAD
        .decode(&options.challenge)
        .map_err(|_| error::INVALID_CHALLENGE)?;
    if challenge.len() < MIN_CHALLENGE_LEN || challenge.len() > MAX_CHALLENGE_LEN {
        return Err(error::INVALID_CHALLENGE.into());
    }
    Ok(challenge)
}

pub(crate) fn passkey_origin(rp_id: &str) -> String {
    format!("https://{rp_id}")
}

/// The WebAuthn client data the authenticator signs over, as the server will hash it.
pub(crate) fn client_data_json(options: &PasskeyOptions) -> Result<Vec<u8>, String> {
    serde_json::to_vec(&json!({
        "type": if options.registration { CLIENT_DATA_TYPE_CREATE } else { CLIENT_DATA_TYPE_GET },
        "challenge": options.challenge, "origin": passkey_origin(&options.rp_id), "crossOrigin": false,
    }))
    .map_err(|_| error::ENCODE_CLIENT_DATA.into())
}

pub(crate) fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

pub(crate) fn is_p256_point(x: &[u8], y: &[u8]) -> bool {
    x.len() == P256_COORDINATE_LEN && y.len() == P256_COORDINATE_LEN
}

/// The body of passkey/register: the credential and its public key as lemond stores them.
pub(crate) fn registration_reply(credential_id: &[u8], x: &[u8], y: &[u8]) -> Value {
    json!({"credential_id": URL_SAFE_NO_PAD.encode(credential_id), "public_key_x": hex(x), "public_key_y": hex(y)})
}

/// The `passkey_assertion` of passkey/unlock.
pub(crate) fn assertion_reply(
    credential_id: &[u8],
    authenticator_data: &[u8],
    signature: &[u8],
    client_data: &[u8],
) -> Value {
    json!({
        "credential_id": URL_SAFE_NO_PAD.encode(credential_id),
        "authenticator_data": URL_SAFE_NO_PAD.encode(authenticator_data),
        "signature": URL_SAFE_NO_PAD.encode(signature),
        "client_data_json": URL_SAFE_NO_PAD.encode(client_data),
    })
}

fn require_main_window(window: &tauri::WebviewWindow, message: &str) -> Result<(), String> {
    if window.label() == MAIN_WINDOW_LABEL {
        Ok(())
    } else {
        Err(message.into())
    }
}

#[cfg(not(target_os = "windows"))]
fn perform(app: tauri::AppHandle, options: PasskeyOptions) -> Result<Value, String> {
    check_options(&options)?;
    let credential_id = if options.registration {
        vec![]
    } else {
        URL_SAFE_NO_PAD
            .decode(&options.credential_id)
            .map_err(|_| error::INVALID_CREDENTIAL_ID)?
    };
    let state = app.state::<PasskeyState>();
    let origin = passkey_origin(&options.rp_id);
    let client_data = client_data_json(&options)?;
    let hash: [u8; 32] = Sha256::digest(&client_data).into();
    let mut service =
        AuthenticatorService::new().map_err(|_| ctap_error::SERVICE_UNAVAILABLE)?;
    service.add_u2f_usb_hid_platform_transports();
    let (status_tx, status_rx) = channel();
    let finished = Arc::new(AtomicBool::new(false));
    let status_done = finished.clone();
    let event_app = app.clone();
    let status_thread = std::thread::spawn(move || {
        while !status_done.load(Ordering::Acquire) {
            let status = match status_rx.recv_timeout(POLL_INTERVAL) {
                Ok(status) => status,
                Err(std::sync::mpsc::RecvTimeoutError::Timeout) => continue,
                Err(_) => break,
            };
            let state = event_app.state::<PasskeyState>();
            let prompt = match status {
                StatusUpdate::PresenceRequired | StatusUpdate::SelectDeviceNotice => PasskeyPrompt::TouchKey,
                StatusUpdate::PinUvError(StatusPinUv::PinRequired(sender)) => {
                    *lock_slot(&state.pin) = Some(sender);
                    PasskeyPrompt::EnterPin
                }
                StatusUpdate::PinUvError(StatusPinUv::InvalidPin(sender, attempts)) => {
                    *lock_slot(&state.pin) = Some(sender);
                    PasskeyPrompt::IncorrectPin(attempts)
                }
                StatusUpdate::PinUvError(StatusPinUv::InvalidUv(_)) => PasskeyPrompt::VerificationFailed,
                StatusUpdate::PinUvError(_) => PasskeyPrompt::VerificationUnavailable,
                StatusUpdate::SelectResultNotice(sender, _) => { let _ = sender.send(None); continue; }
                StatusUpdate::InteractiveManagement(_) => continue,
            };
            emit_prompt(&event_app, prompt);
        }
    });
    let (result_tx, result_rx) = channel::<Result<Value, String>>();
    let start = if options.registration {
        service.register(PASSKEY_TIMEOUT_MS.into(), RegisterArgs {
            client_data_hash: hash,
            relying_party: RelyingParty { id: options.rp_id.clone(), name: Some(RP_NAME.into()) },
            origin: origin.clone(),
            user: PublicKeyCredentialUserEntity { id: options.user_id.as_bytes().to_vec(), name: Some(options.user_id), display_name: Some(options.device_name) },
            pub_cred_params: vec![PublicKeyCredentialParameters { alg: COSEAlgorithm::ES256 }],
            exclude_list: vec![], user_verification_req: UserVerificationRequirement::Required,
            resident_key_req: ResidentKeyRequirement::Discouraged,
            extensions: AuthenticationExtensionsClientInputs::default(), pin: None, use_ctap1_fallback: false,
        }, status_tx, StateCallback::new(Box::new(move |result: authenticator::Result<authenticator::RegisterResult>| {
            let value = result.map_err(|_| error::REGISTRATION_FAILED.to_string()).and_then(|result| {
                let data = result.att_obj.auth_data;
                if data.flags.bits() & USER_PRESENT_AND_VERIFIED != USER_PRESENT_AND_VERIFIED { return Err(error::USER_VERIFICATION_REQUIRED.into()); }
                let credential = data.credential_data.ok_or(ctap_error::NO_CREDENTIAL)?;
                match credential.credential_public_key.key {
                    COSEKeyType::EC2(key) if is_p256_point(&key.x, &key.y) => {
                        Ok(registration_reply(&credential.credential_id, &key.x, &key.y))
                    }
                    _ => Err(ctap_error::NOT_P256.into()),
                }
            });
            let _ = result_tx.send(value);
        })))
    } else {
        service.sign(PASSKEY_TIMEOUT_MS.into(), SignArgs {
            client_data_hash: hash, origin, relying_party_id: options.rp_id,
            allow_list: vec![PublicKeyCredentialDescriptor { id: credential_id, transports: vec![Transport::USB] }],
            user_verification_req: UserVerificationRequirement::Required, user_presence_req: true,
            extensions: AuthenticationExtensionsClientInputs::default(), pin: None, use_ctap1_fallback: false,
        }, status_tx, StateCallback::new(Box::new(move |result: authenticator::Result<authenticator::SignResult>| {
            let value = result.map_err(|_| error::VERIFICATION_FAILED.to_string()).and_then(|result| {
                let assertion = result.assertion;
                if assertion.auth_data.flags.bits() & USER_PRESENT_AND_VERIFIED != USER_PRESENT_AND_VERIFIED { return Err(error::USER_VERIFICATION_REQUIRED.into()); }
                let id = assertion.credentials.ok_or(ctap_error::NO_CREDENTIAL)?.id;
                Ok(assertion_reply(&id, &assertion.auth_data.to_vec(), &assertion.signature, &client_data))
            });
            let _ = result_tx.send(value);
        })))
    };
    let deadline = Instant::now() + Duration::from_millis(PASSKEY_TIMEOUT_MS.into()) + RESULT_GRACE;
    let result = if start.is_err() {
        Err(ctap_error::CANNOT_START.into())
    } else {
        loop {
            if state.cancelled.load(Ordering::Acquire) || Instant::now() >= deadline {
                break Err(error::CANCELLED_OR_TIMED_OUT.into());
            }
            match result_rx.recv_timeout(POLL_INTERVAL) {
                Ok(value) => break value,
                Err(std::sync::mpsc::RecvTimeoutError::Timeout) => continue,
                Err(_) => break Err(ctap_error::KEY_DISCONNECTED.into()),
            }
        }
    };
    let _ = service.cancel();
    finished.store(true, Ordering::Release);
    let _ = status_thread.join();
    *lock_slot(&state.pin) = None;
    result
}

#[tauri::command]
pub async fn nexus_passkey(
    app: tauri::AppHandle,
    window: tauri::WebviewWindow,
    options: PasskeyOptions,
) -> Result<Value, String> {
    require_main_window(&window, error::MAIN_WINDOW_ONLY)?;
    check_options(&options)?;
    #[cfg(target_os = "windows")]
    let native_window = window.hwnd().map_err(|_| error::NO_WINDOW_HANDLE)?.0 as isize;
    let state = app.state::<PasskeyState>();
    if state.running.swap(true, Ordering::AcqRel) {
        return Err(error::ALREADY_RUNNING.into());
    }
    state.cancelled.store(false, Ordering::Release);
    let worker_app = app.clone();
    let result = tauri::async_runtime::spawn_blocking(move || {
        #[cfg(target_os = "windows")]
        { windows_passkey::perform(worker_app, native_window, options) }
        #[cfg(not(target_os = "windows"))]
        { perform(worker_app, options) }
    }).await;
    state.running.store(false, Ordering::Release);
    result.map_err(|_| error::OPERATION_FAILED.to_string())?
}

#[tauri::command]
pub fn nexus_passkey_pin(
    app: tauri::AppHandle,
    window: tauri::WebviewWindow,
    pin: String,
) -> Result<(), String> {
    require_main_window(&window, error::INVALID_WINDOW)?;
    if pin.len() < PIN_MIN_BYTES || pin.len() > PIN_MAX_BYTES {
        return Err(pin_length_error());
    }
    app.state::<PasskeyState>()
        .pin
        .lock()
        .map_err(|_| error::PIN_SERVICE_UNAVAILABLE)?
        .take()
        .ok_or(error::NO_PIN_REQUESTED)?
        .send(Pin::new(&pin))
        .map_err(|_| error::PIN_REQUEST_EXPIRED.into())
}

#[tauri::command]
pub fn nexus_passkey_cancel(
    app: tauri::AppHandle,
    window: tauri::WebviewWindow,
) -> Result<(), String> {
    require_main_window(&window, error::INVALID_WINDOW)?;
    let state = app.state::<PasskeyState>();
    state.cancelled.store(true, Ordering::Release);
    #[cfg(target_os = "windows")]
    windows_passkey::cancel(&state)?;
    Ok(())
}
