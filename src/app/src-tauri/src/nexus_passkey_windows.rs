use super::{
    assertion_reply, check_options, client_data_json, emit_prompt, error, is_p256_point, lock_slot, registration_reply,
    PasskeyOptions, PasskeyPrompt, PasskeyState, PASSKEY_TIMEOUT_MS, RP_NAME, USER_PRESENT_AND_VERIFIED,
};
use authenticator::{
    crypto::{COSEAlgorithm, COSEKeyType, Curve},
    ctap2::attestation::AuthenticatorData,
};
use base64::{engine::general_purpose::URL_SAFE_NO_PAD, Engine};
use serde::Deserialize;
use serde_json::Value;
use sha2::{Digest, Sha256};
use std::sync::atomic::Ordering;
use tauri::Manager;
use windows::{
    core::PCWSTR,
    Win32::{Foundation::HWND, Networking::WindowsWebServices::*},
};

/// rpIdHash (32), flags (1) and signCount (4) precede any attested credential data.
const RP_ID_HASH_LEN: usize = 32;
const FLAGS_OFFSET: usize = RP_ID_HASH_LEN;
const MIN_AUTHENTICATOR_DATA_LEN: usize = 37;

mod windows_error {
    pub const INVALID_RELYING_PARTY: &str = "The passkey returned an invalid relying party";
    pub const INVALID_CREDENTIAL_DATA: &str = "The passkey returned invalid credential data";
    pub const NO_CREDENTIAL: &str = "The passkey returned no credential";
    pub const NOT_P256: &str = "The passkey did not create a P-256 credential";
    pub const CANCEL_FAILED: &str = "Cannot cancel the Windows passkey request";
    pub const SERVICE_UNAVAILABLE: &str = "Cannot start the Windows passkey service";
    pub const DIFFERENT_CREDENTIAL: &str = "The passkey returned a different credential";
}

struct Cancellation<'a>(&'a PasskeyState);

impl Drop for Cancellation<'_> {
    fn drop(&mut self) {
        *lock_slot(&self.0.cancellation) = None;
    }
}

/// A NUL-terminated UTF-16 copy for the WebAuthn API; keep it alive across the call.
fn wide(text: &str) -> Vec<u16> {
    text.encode_utf16().chain(Some(0)).collect()
}

fn verified_data<'a>(bytes: &'a [u8], rp_id: &str) -> Result<&'a [u8], String> {
    if bytes.len() < MIN_AUTHENTICATOR_DATA_LEN || bytes[..RP_ID_HASH_LEN] != Sha256::digest(rp_id.as_bytes())[..] {
        return Err(windows_error::INVALID_RELYING_PARTY.into());
    }
    if bytes[FLAGS_OFFSET] & USER_PRESENT_AND_VERIFIED != USER_PRESENT_AND_VERIFIED {
        return Err(error::USER_VERIFICATION_REQUIRED.into());
    }
    Ok(bytes)
}

fn registration_result(bytes: &[u8], rp_id: &str) -> Result<Value, String> {
    let bytes = verified_data(bytes, rp_id)?;
    let data = AuthenticatorData::deserialize(serde::de::value::BorrowedBytesDeserializer::<
        serde::de::value::Error,
    >::new(bytes))
    .map_err(|_| windows_error::INVALID_CREDENTIAL_DATA)?;
    let credential = data
        .credential_data
        .ok_or(windows_error::NO_CREDENTIAL)?;
    if credential.credential_id.is_empty()
        || credential.credential_public_key.alg != COSEAlgorithm::ES256
    {
        return Err(windows_error::NOT_P256.into());
    }
    match credential.credential_public_key.key {
        COSEKeyType::EC2(key) if key.curve == Curve::SECP256R1 && is_p256_point(&key.x, &key.y) => {
            Ok(registration_reply(&credential.credential_id, &key.x, &key.y))
        }
        _ => Err(windows_error::NOT_P256.into()),
    }
}

pub(super) fn cancel(state: &PasskeyState) -> Result<(), String> {
    if let Some(id) = *lock_slot(&state.cancellation) {
        unsafe { WebAuthNCancelCurrentOperation(&id) }
            .map_err(|_| windows_error::CANCEL_FAILED)?;
    }
    Ok(())
}

pub(super) fn perform(
    app: tauri::AppHandle,
    hwnd: isize,
    options: PasskeyOptions,
) -> Result<Value, String> {
    check_options(&options)?;
    let state = app.state::<PasskeyState>();
    let mut cancellation = unsafe { WebAuthNGetCancellationId() }
        .map_err(|_| windows_error::SERVICE_UNAVAILABLE)?;
    *lock_slot(&state.cancellation) = Some(cancellation);
    let _cancellation = Cancellation(&state);
    if state.cancelled.load(Ordering::Acquire) {
        return Err(error::CANCELLED_OR_TIMED_OUT.into());
    }
    emit_prompt(&app, PasskeyPrompt::WindowsDialog);
    let rp_id = wide(&options.rp_id);
    let rp_name = wide(RP_NAME);
    let display_name = wide(&options.device_name);
    let user_name = wide(&options.user_id);
    let mut user_id = options.user_id.as_bytes().to_vec();
    let mut client_json = client_data_json(&options)?;
    let client = WEBAUTHN_CLIENT_DATA {
        dwVersion: WEBAUTHN_CLIENT_DATA_CURRENT_VERSION,
        cbClientDataJSON: client_json.len() as u32,
        pbClientDataJSON: client_json.as_mut_ptr(),
        pwszHashAlgId: WEBAUTHN_HASH_ALGORITHM_SHA_256,
    };
    let hwnd = HWND(hwnd as *mut _);
    if options.registration {
        let rp = WEBAUTHN_RP_ENTITY_INFORMATION {
            dwVersion: WEBAUTHN_RP_ENTITY_INFORMATION_CURRENT_VERSION,
            pwszId: PCWSTR(rp_id.as_ptr()),
            pwszName: PCWSTR(rp_name.as_ptr()),
            ..Default::default()
        };
        let user = WEBAUTHN_USER_ENTITY_INFORMATION {
            dwVersion: WEBAUTHN_USER_ENTITY_INFORMATION_CURRENT_VERSION,
            cbId: user_id.len() as u32,
            pbId: user_id.as_mut_ptr(),
            pwszName: PCWSTR(user_name.as_ptr()),
            pwszDisplayName: PCWSTR(display_name.as_ptr()),
            ..Default::default()
        };
        let mut algorithm = WEBAUTHN_COSE_CREDENTIAL_PARAMETER {
            dwVersion: WEBAUTHN_COSE_CREDENTIAL_PARAMETER_CURRENT_VERSION,
            pwszCredentialType: WEBAUTHN_CREDENTIAL_TYPE_PUBLIC_KEY,
            lAlg: WEBAUTHN_COSE_ALGORITHM_ECDSA_P256_WITH_SHA256,
        };
        let algorithms = WEBAUTHN_COSE_CREDENTIAL_PARAMETERS {
            cCredentialParameters: 1,
            pCredentialParameters: &mut algorithm,
        };
        let settings = WEBAUTHN_AUTHENTICATOR_MAKE_CREDENTIAL_OPTIONS {
            dwVersion: WEBAUTHN_AUTHENTICATOR_MAKE_CREDENTIAL_OPTIONS_VERSION_2,
            dwTimeoutMilliseconds: PASSKEY_TIMEOUT_MS,
            dwAuthenticatorAttachment: WEBAUTHN_AUTHENTICATOR_ATTACHMENT_ANY,
            dwUserVerificationRequirement: WEBAUTHN_USER_VERIFICATION_REQUIREMENT_REQUIRED,
            dwAttestationConveyancePreference: WEBAUTHN_ATTESTATION_CONVEYANCE_PREFERENCE_NONE,
            pCancellationId: &mut cancellation,
            ..Default::default()
        };
        let credential = unsafe {
            WebAuthNAuthenticatorMakeCredential(
                hwnd,
                &rp,
                &user,
                &algorithms,
                &client,
                Some(&settings),
            )
        }
        .map_err(|_| error::REGISTRATION_FAILED)?;
        if credential.is_null() {
            return Err(windows_error::NO_CREDENTIAL.into());
        }
        let result = unsafe {
            let credential = &*credential;
            if credential.pbAuthenticatorData.is_null() || (credential.cbAuthenticatorData as usize) < MIN_AUTHENTICATOR_DATA_LEN {
                Err(windows_error::INVALID_CREDENTIAL_DATA.into())
            } else {
                registration_result(
                    std::slice::from_raw_parts(
                        credential.pbAuthenticatorData,
                        credential.cbAuthenticatorData as usize,
                    ),
                    &options.rp_id,
                )
            }
        };
        unsafe { WebAuthNFreeCredentialAttestation(Some(credential)) };
        result
    } else {
        let mut id = URL_SAFE_NO_PAD
            .decode(&options.credential_id)
            .map_err(|_| error::INVALID_CREDENTIAL_ID)?;
        if id.is_empty() {
            return Err(error::INVALID_CREDENTIAL_ID.into());
        }
        let mut credential = WEBAUTHN_CREDENTIAL {
            dwVersion: WEBAUTHN_CREDENTIAL_CURRENT_VERSION,
            cbId: id.len() as u32,
            pbId: id.as_mut_ptr(),
            pwszCredentialType: WEBAUTHN_CREDENTIAL_TYPE_PUBLIC_KEY,
        };
        let settings = WEBAUTHN_AUTHENTICATOR_GET_ASSERTION_OPTIONS {
            dwVersion: WEBAUTHN_AUTHENTICATOR_GET_ASSERTION_OPTIONS_VERSION_2,
            dwTimeoutMilliseconds: PASSKEY_TIMEOUT_MS,
            CredentialList: WEBAUTHN_CREDENTIALS {
                cCredentials: 1,
                pCredentials: &mut credential,
            },
            dwAuthenticatorAttachment: WEBAUTHN_AUTHENTICATOR_ATTACHMENT_ANY,
            dwUserVerificationRequirement: WEBAUTHN_USER_VERIFICATION_REQUIREMENT_REQUIRED,
            pCancellationId: &mut cancellation,
            ..Default::default()
        };
        let assertion = unsafe {
            WebAuthNAuthenticatorGetAssertion(
                hwnd,
                PCWSTR(rp_id.as_ptr()),
                &client,
                Some(&settings),
            )
        }
        .map_err(|_| error::VERIFICATION_FAILED)?;
        if assertion.is_null() {
            return Err(windows_error::NO_CREDENTIAL.into());
        }
        let result = unsafe {
            let assertion = &*assertion;
            if assertion.pbAuthenticatorData.is_null()
                || assertion.pbSignature.is_null()
                || assertion.Credential.pbId.is_null()
                || (assertion.cbAuthenticatorData as usize) < MIN_AUTHENTICATOR_DATA_LEN
                || assertion.cbSignature == 0
            {
                Err(windows_error::INVALID_CREDENTIAL_DATA.into())
            } else {
                let data = std::slice::from_raw_parts(
                    assertion.pbAuthenticatorData,
                    assertion.cbAuthenticatorData as usize,
                );
                let returned_id = std::slice::from_raw_parts(
                    assertion.Credential.pbId,
                    assertion.Credential.cbId as usize,
                );
                if returned_id != id {
                    Err(windows_error::DIFFERENT_CREDENTIAL.into())
                } else {
                    let signature = std::slice::from_raw_parts(assertion.pbSignature, assertion.cbSignature as usize);
                    verified_data(data, &options.rp_id).map(|_| assertion_reply(returned_id, data, signature, &client_json))
                }
            }
        };
        unsafe { WebAuthNFreeAssertion(assertion) };
        result
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_wrong_relying_party_and_missing_verification() {
        let mut data = Sha256::digest(b"nexus.example").to_vec();
        data.extend_from_slice(&[5, 0, 0, 0, 0]);
        assert!(verified_data(&data, "nexus.example").is_ok());
        assert!(verified_data(&data, "other.example").is_err());
        data[32] = 1;
        assert!(verified_data(&data, "nexus.example").is_err());
        data[32] = 4;
        assert!(verified_data(&data, "nexus.example").is_err());
        assert!(verified_data(&data[..36], "nexus.example").is_err());
    }

    #[test]
    fn converts_attested_p256_credentials_and_rejects_truncation() {
        let mut data = Sha256::digest(b"nexus.example").to_vec();
        data.extend_from_slice(&[0x45, 0, 0, 0, 0]);
        data.extend_from_slice(&[0; 16]);
        data.extend_from_slice(&[0, 3, 1, 2, 3]);
        data.extend_from_slice(&[0xa5, 1, 2, 3, 0x26, 0x20, 1, 0x21, 0x58, 32]);
        data.extend_from_slice(&[1; 32]);
        data.extend_from_slice(&[0x22, 0x58, 32]);
        data.extend_from_slice(&[2; 32]);
        let reply = registration_result(&data, "nexus.example").unwrap();
        assert_eq!(reply["credential_id"], "AQID");
        assert_eq!(reply["public_key_x"], "01".repeat(32));
        assert_eq!(reply["public_key_y"], "02".repeat(32));
        assert!(registration_result(&data[..data.len() - 1], "nexus.example").is_err());
        assert!(registration_result(&data, "other.example").is_err());
        data[32] = 0x41;
        assert!(registration_result(&data, "nexus.example").is_err());
    }

    #[test]
    fn clears_the_cancellation_id_when_an_operation_ends() {
        let state = PasskeyState::default();
        *lock_slot(&state.cancellation) = Some(windows::core::GUID::zeroed());
        {
            let _operation = Cancellation(&state);
        }
        assert!(lock_slot(&state.cancellation).is_none());
    }
}
