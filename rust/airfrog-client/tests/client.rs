// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! airfrog-client against the fake Airfrog.

use airfrog_client::{
    Airfrog, AirfrogError, ExtensionFlags, Interface, Operation, PinLevel, ResetPins, RgbFlags,
    Service, StatusLedMode,
};
use airfrog_fake::awp::{self, CloseCode, MessageType};
use airfrog_fake::{Config, Device, Fake, Target};
use std::time::Duration;

fn fake(config: Config) -> Fake {
    Fake::start(config)
}

#[tokio::test]
async fn connect_reads_hello_and_target() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    assert_eq!(airfrog.revision(), 1);
    assert_eq!(airfrog.max_transfer(), 4096);
    let target = airfrog.target();
    assert!(target.identified());
    assert!(target.offers(Service::PICOBOOT_RP2350_SWD));
    drop(airfrog);
    assert!(f.finish().closes.is_empty());
}

#[tokio::test]
async fn a_password_logs_in_and_signs_every_message() {
    let f = fake(Config {
        password: Some("frog".to_string()),
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), Some("frog")).await.unwrap();
    airfrog.claim(Duration::from_secs(1)).await.unwrap();
    airfrog.release();
    drop(airfrog);
    let record = f.finish();
    assert!(record.closes.is_empty(), "{:?}", record.closes);
    assert_eq!(
        record.kinds(),
        [
            MessageType::LOGIN.0,
            MessageType::CLAIM.0,
            MessageType::RELEASE.0
        ]
    );
}

#[tokio::test]
async fn a_wrong_or_missing_password_fails() {
    let f = fake(Config {
        password: Some("frog".to_string()),
        connections: 2,
        ..Config::default()
    });
    let e = Airfrog::connect(f.host(), None).await.unwrap_err();
    assert_eq!(e, AirfrogError::PasswordRequired);
    let e = Airfrog::connect(f.host(), Some("toad")).await.unwrap_err();
    assert_eq!(e, AirfrogError::LoginFailed);
    assert_eq!(f.finish().closes, [CloseCode::LOGIN_FAILED.0]);
}

/// Claims are counted.  The response to RELEASE, sent without waiting, is
/// read before the next request, which the fake checks.
#[tokio::test]
async fn claims_are_counted_and_release_is_finished() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let timeout = Duration::from_secs(1);
    airfrog.claim(timeout).await.unwrap();
    airfrog.claim(timeout).await.unwrap();
    airfrog.release();
    airfrog.release();
    airfrog.claim(timeout).await.unwrap();
    airfrog.release();
    drop(airfrog);
    let record = f.finish();
    assert!(record.closes.is_empty(), "{:?}", record.closes);
    assert_eq!(
        record.kinds(),
        [
            MessageType::CLAIM.0,
            MessageType::RELEASE.0,
            MessageType::CLAIM.0,
            MessageType::RELEASE.0
        ]
    );
}

#[tokio::test]
async fn a_claim_held_elsewhere_is_busy() {
    let f = fake(Config {
        busy_claims: 1,
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let timeout = Duration::from_secs(1);
    let e = airfrog.claim(timeout).await.unwrap_err();
    assert_eq!(e, AirfrogError::Busy(String::new()));
    assert_eq!(e.to_string(), "Target in use. Try again later.");
    airfrog.claim(timeout).await.unwrap();
    airfrog.release();
}

#[tokio::test]
async fn a_wait_fails_when_another_client_has_the_claim() {
    let f = fake(Config {
        connections: 2,
        claim_lasts: Duration::from_millis(500),
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let other = Airfrog::connect(f.host(), None).await.unwrap();
    let timeout = Duration::from_secs(1);
    airfrog.claim(timeout).await.unwrap();
    std::thread::sleep(Duration::from_millis(600));
    other.claim(timeout).await.unwrap();
    let e = airfrog
        .wait_for_target(Duration::from_secs(5), |_| false)
        .await
        .unwrap_err();
    assert_eq!(e, AirfrogError::Busy(String::new()));
}

#[tokio::test]
async fn a_wait_continues_while_a_restart_waits() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    airfrog.claim(Duration::from_secs(1)).await.unwrap();
    f.restart_waiting();
    let found = airfrog
        .wait_for_target(Duration::from_millis(2500), |_| false)
        .await
        .unwrap();
    assert!(found.is_none());
    airfrog.release();
    drop(airfrog);
    let kinds = f.finish().kinds();
    // The claim, then two renewals.
    let claims = kinds.iter().filter(|&&k| k == MessageType::CLAIM.0);
    assert_eq!(claims.count(), 3, "{kinds:?}");
}

#[tokio::test]
async fn a_claim_held_by_an_extension_is_busy_with_its_name() {
    let f = fake(Config {
        busy_claims: 1,
        busy_holder: "watchdog".to_string(),
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let e = airfrog.claim(Duration::from_secs(1)).await.unwrap_err();
    assert_eq!(e, AirfrogError::Busy("watchdog".to_string()));
    assert_eq!(
        e.to_string(),
        "Target in use by extension \"watchdog\". Try again later."
    );
}

#[tokio::test]
async fn a_claim_while_airfrog_restarts_fails() {
    let f = fake(Config {
        restarting_claims: 1,
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let e = airfrog.claim(Duration::from_secs(1)).await.unwrap_err();
    assert_eq!(e, AirfrogError::Restarting);
}

#[tokio::test]
async fn reset_boot_reaches_the_boot_rom() {
    let f = fake(Config {
        target: Target::one_rom_running(),
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    airfrog.reset_boot().await.unwrap();
    let target = airfrog
        .wait_for_target(Duration::from_secs(2), |t| {
            t.identified() && t.offers(Service::PICOBOOT_RP2350_SWD)
        })
        .await
        .unwrap();
    assert!(target.is_some());
    drop(airfrog);
    let record = f.finish();
    assert_eq!(
        record.kinds(),
        [
            MessageType::CLAIM.0,
            MessageType::TARGET_CMD.0,
            MessageType::RELEASE.0
        ]
    );
    assert_eq!(record.received[1].operation, Operation::RESET_RESET_BOOT.0);
}

/// Where Airfrog has ended the claim, CLAIM and the command are sent again.
#[tokio::test]
async fn an_ended_claim_is_claimed_again() {
    let f = fake(Config {
        claim_ends_before: Some(0),
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    airfrog.claim(Duration::from_secs(1)).await.unwrap();
    airfrog
        .target_cmd(
            Service::PICOBOOT_RP2350_SWD,
            Operation::PICOBOOT_RP2350_SWD_INTERFACE_RESET,
            &[],
            Duration::from_secs(1),
        )
        .await
        .unwrap();
    airfrog.release();
    drop(airfrog);
    assert_eq!(
        f.finish().kinds(),
        [
            MessageType::CLAIM.0,
            MessageType::TARGET_CMD.0,
            MessageType::CLAIM.0,
            MessageType::TARGET_CMD.0,
            MessageType::RELEASE.0
        ]
    );
}

#[tokio::test]
async fn a_service_not_offered_fails() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    airfrog.claim(Duration::from_secs(1)).await.unwrap();
    let e = airfrog
        .target_cmd(
            Service::PICOBOOT_ORICP,
            Operation::PICOBOOT_ORICP_INTERFACE_RESET,
            &[],
            Duration::from_secs(1),
        )
        .await
        .unwrap_err();
    assert_eq!(e, AirfrogError::NotOffered);
    airfrog.release();
}

#[tokio::test]
async fn waiting_for_a_target_that_doesnt_arrive_returns_none() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let found = airfrog
        .wait_for_target(Duration::from_millis(200), |t| {
            t.offers(Service::PICOBOOT_ORICP)
        })
        .await
        .unwrap();
    assert_eq!(found, None);
}

/// An unsolicited TARGET is recorded.
#[tokio::test]
async fn an_unsolicited_target_is_recorded() {
    let f = fake(Config {
        change_target_after: Some((0, Target::nothing())),
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    airfrog.claim(Duration::from_secs(1)).await.unwrap();
    let target = airfrog
        .wait_for_target(Duration::from_secs(1), |t| {
            !t.offers(Service::PICOBOOT_RP2350_SWD)
        })
        .await
        .unwrap()
        .unwrap();
    assert!(target.identified());
    airfrog.release();
}

fn pins(boot_pin: Option<&str>) -> ResetPins {
    ResetPins {
        reset_pin: "J1-4".to_string(),
        reset_level: PinLevel::LOW,
        reset_ms: 20,
        boot_pin: boot_pin.map(str::to_string),
        boot_level: PinLevel::LOW,
        boot_delay_ms: 10,
        boot_hold_ms: 100,
    }
}

/// RESET_PINS resets a target without a pin map, with the fields as AWP
/// lays them out.
#[tokio::test]
async fn reset_pins_sends_the_pins_and_timings() {
    let f = fake(Config {
        target: Target::nothing(),
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    assert!(
        !airfrog
            .target()
            .supports(Service::RESET, Operation::RESET_RESET_BOOT)
    );
    airfrog.reset_pins(&pins(Some("J1-6"))).await.unwrap();
    let found = airfrog
        .wait_for_target(Duration::from_secs(1), |t| {
            t.offers(Service::PICOBOOT_RP2350_SWD)
        })
        .await
        .unwrap();
    assert!(found.is_some());
    drop(airfrog);
    let record = f.finish();
    let cmd = &record.received[1];
    assert_eq!(cmd.operation, Operation::RESET_RESET_PINS.0);
    let mut expected = b"J1-4\0\0\0\0".to_vec();
    expected.extend_from_slice(&[1, 0, 20, 0]);
    expected.extend_from_slice(b"J1-6\0\0\0\0");
    expected.extend_from_slice(&[1, 0, 10, 0, 100, 0, 0, 0]);
    assert_eq!(cmd.fields, expected);
}

#[tokio::test]
async fn a_pin_name_longer_than_8_bytes_isnt_sent() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let e = airfrog
        .reset_pins(&pins(Some("BOOTSEL_PIN")))
        .await
        .unwrap_err();
    assert_eq!(e, AirfrogError::PinName("BOOTSEL_PIN".to_string()));
    drop(airfrog);
    assert!(f.finish().received.is_empty());
}

/// A login straight after a failed one is blocked, with the seconds left.
#[tokio::test]
async fn a_login_after_a_failed_one_is_blocked() {
    let f = fake(Config {
        password: Some("frog".to_string()),
        connections: 2,
        login_block: Duration::from_secs(30),
        ..Config::default()
    });
    let e = Airfrog::connect(f.host(), Some("toad")).await.unwrap_err();
    assert_eq!(e, AirfrogError::LoginFailed);
    let e = Airfrog::connect(f.host(), Some("frog")).await.unwrap_err();
    assert_eq!(e, AirfrogError::LoginBlocked(Some(30)));
    assert_eq!(
        e.to_string(),
        "Too many failed login attempts. Retry in 30 seconds."
    );
    assert_eq!(
        f.finish().closes,
        [CloseCode::LOGIN_FAILED.0, CloseCode::LOGIN_BLOCKED.0]
    );
}

/// IDENTIFY listing One ROM finds a One ROM that SWD doesn't, and Airfrog
/// sends the new TARGET before the response.
#[tokio::test]
async fn identify_finds_a_one_rom_swd_doesnt() {
    use airfrog_client::{Firmware, IdentifyFlag, IdentifyResult};
    let f = fake(Config {
        target: Target::nothing(),
        identify_finds: Some(Target::one_rom_running()),
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let results = airfrog
        .identify(IdentifyFlag(0), &[Firmware::ONE_ROM])
        .await
        .unwrap();
    assert_eq!(results, [IdentifyResult::MATCHED]);
    assert!(airfrog.target().offers(Service::PICOBOOT_ORICP));
    drop(airfrog);
    let record = f.finish();
    assert_eq!(
        record.kinds(),
        [
            MessageType::CLAIM.0,
            MessageType::IDENTIFY.0,
            MessageType::RELEASE.0
        ]
    );
    assert_eq!(record.received[1].fields, [0, 0, 1, 0, 1, 0, 0, 0]);
}

#[tokio::test]
async fn identify_reports_a_firmware_that_doesnt_respond() {
    use airfrog_client::{Firmware, IdentifyFlag, IdentifyResult};
    let f = fake(Config {
        target: Target::nothing(),
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let results = airfrog
        .identify(IdentifyFlag(0), &[Firmware::ONE_ROM])
        .await
        .unwrap();
    assert_eq!(results, [IdentifyResult::NO_RESPONSE]);
    assert!(!airfrog.target().offers(Service::PICOBOOT_ORICP));
}

#[test]
fn one_second_is_singular() {
    assert_eq!(
        AirfrogError::LoginBlocked(Some(1)).to_string(),
        "Too many failed login attempts. Retry in 1 second."
    );
}

/// A handled signal makes a read fail with EINTR, for example Ctrl-C caught
/// by a client. On Linux a read with a timeout fails even when the handler
/// has SA_RESTART. The handler here doesn't, so the read fails on every
/// platform. Claims read the fake's RELEASE response, which it sends 30 ms
/// late, while signals arrive every millisecond.
#[cfg(unix)]
#[tokio::test]
async fn reads_continue_after_a_signal() {
    use std::sync::Arc;
    use std::sync::atomic::{AtomicBool, Ordering};

    extern "C" fn ignore(_: libc::c_int) {}
    // SAFETY: installs a handler that does nothing, for SIGUSR1, which
    // nothing else in this test binary uses.
    unsafe {
        let mut action: libc::sigaction = std::mem::zeroed();
        action.sa_sigaction = ignore as *const () as usize;
        libc::sigaction(libc::SIGUSR1, &action, std::ptr::null_mut());
    }

    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    // SAFETY: pthread_self has no preconditions.
    let thread = unsafe { libc::pthread_self() } as usize;
    let done = Arc::new(AtomicBool::new(false));
    let signalling = done.clone();
    let signaller = std::thread::spawn(move || {
        let mut sent = 0;
        while !signalling.load(Ordering::Relaxed) {
            // SAFETY: the thread runs until `done` is set, after which no
            // signal is sent.
            unsafe { libc::pthread_kill(thread as libc::pthread_t, libc::SIGUSR1) };
            sent += 1;
            std::thread::sleep(Duration::from_millis(1));
        }
        sent
    });
    for _ in 0..10 {
        airfrog.claim(Duration::from_secs(1)).await.unwrap();
        airfrog.release();
    }
    done.store(true, Ordering::Relaxed);
    assert!(signaller.join().unwrap() > 100);
    drop(airfrog);
    assert!(f.finish().closes.is_empty());
}

/// A process stopped during a read and continued after the read's deadline,
/// for example a suspended client. The response arrived meanwhile and is
/// read. The signal's handler sleeps past the deadline in place of the stop.
#[cfg(unix)]
#[tokio::test]
async fn a_read_interrupted_past_its_deadline_reads_what_arrived() {
    extern "C" fn sleep(_: libc::c_int) {
        // SAFETY: nanosleep is async-signal-safe.
        unsafe {
            let time = libc::timespec {
                tv_sec: 0,
                tv_nsec: 300_000_000,
            };
            libc::nanosleep(&time, std::ptr::null_mut());
        }
    }
    // SAFETY: installs a handler for SIGUSR2, which nothing else in this
    // test binary uses.
    unsafe {
        let mut action: libc::sigaction = std::mem::zeroed();
        action.sa_sigaction = sleep as *const () as usize;
        libc::sigaction(libc::SIGUSR2, &action, std::ptr::null_mut());
    }

    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    airfrog.claim(Duration::from_secs(1)).await.unwrap();
    airfrog.release();
    // SAFETY: pthread_self has no preconditions.
    let thread = unsafe { libc::pthread_self() } as usize;
    let signaller = std::thread::spawn(move || {
        // During the claim's read of the RELEASE response, which the fake
        // sends 30 ms late.
        std::thread::sleep(Duration::from_millis(10));
        // SAFETY: the thread is blocked in the claim below.
        unsafe { libc::pthread_kill(thread as libc::pthread_t, libc::SIGUSR2) };
    });
    airfrog.claim(Duration::from_millis(200)).await.unwrap();
    signaller.join().unwrap();
    airfrog.release();
    drop(airfrog);
    assert!(f.finish().closes.is_empty());
}

/// A response is the next message with RESPONSE set.  EXT_NOTIFY before it
/// is ignored.
#[tokio::test]
async fn ext_notify_before_a_response_is_ignored() {
    let f = fake(Config {
        notify_before: Some(0),
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    airfrog.claim(Duration::from_secs(1)).await.unwrap();
    airfrog.release();
    assert!(!airfrog.is_closed());
}

#[tokio::test]
async fn a_response_without_response_set_closes_the_connection() {
    let f = fake(Config {
        response_flag: false,
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let e = airfrog.claim(Duration::from_secs(1)).await.unwrap_err();
    assert!(matches!(e, AirfrogError::InvalidMessage(_)), "{e:?}");
    assert!(airfrog.is_closed());
}

/// An ESP-IDF image of `len` bytes with `model` at IMAGE_MODEL_OFFSET and
/// version 0.3.0, the fake's.
fn image_of(len: usize, model: u16) -> Vec<u8> {
    versioned(len, model, "0.3.0")
}

/// [`image_of()`] with `version` in its app description.
fn versioned(len: usize, model: u16, version: &str) -> Vec<u8> {
    let mut image = vec![0u8; len];
    image[0] = 0xE9;
    if len >= airfrog_fake::IMAGE_HEAD_LEN {
        let at = airfrog_fake::IMAGE_HEAD_LEN - 2;
        image[at..at + 2].copy_from_slice(&model.to_le_bytes());
        image[48..48 + version.len()].copy_from_slice(version.as_bytes());
    }
    image
}

/// A fake over the access point started with the recovery button.
fn button() -> Config {
    Config {
        interface: awp::Interface::AP_BUTTON,
        ..Config::default()
    }
}

#[tokio::test]
async fn an_update_of_another_model_fails_with_image_invalid_before_anything_is_accepted() {
    // In writes of the largest size, and in writes smaller than the image's
    // head.
    for max_transfer in [4096, 100] {
        let f = fake(Config {
            max_transfer,
            interface: awp::Interface::AP_BUTTON,
            ..Config::default()
        });
        let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
        let result = airfrog.ota_write(&image_of(5000, 2), None).await;
        assert!(
            matches!(result, Err(AirfrogError::ImageInvalid)),
            "{max_transfer}: {result:?}"
        );
        drop(airfrog);
        let record = f.finish();
        assert_eq!(record.device.ota_image, None);
    }
}

#[tokio::test]
async fn an_update_of_this_model_in_small_writes_is_accepted() {
    let f = fake(Config {
        max_transfer: 100,
        interface: awp::Interface::AP_BUTTON,
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let image = image_of(5000, 1);
    airfrog.ota_write(&image, None).await.unwrap();
    airfrog.ota_finish().await.unwrap();
    drop(airfrog);
    assert_eq!(f.finish().device.ota_image, Some(image));
}

#[tokio::test]
async fn an_update_shorter_than_the_models_offset_fails_at_ota_finish() {
    let f = fake(button());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    airfrog.ota_write(&image_of(100, 1), None).await.unwrap();
    let result = airfrog.ota_finish().await;
    assert!(
        matches!(result, Err(AirfrogError::ImageInvalid)),
        "{result:?}"
    );
    drop(airfrog);
    assert_eq!(f.finish().device.ota_image, None);
}

#[tokio::test]
async fn an_update_that_isnt_an_esp_idf_image_fails_with_image_invalid() {
    let f = fake(button());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let mut image = image_of(5000, 1);
    image[0] = 0;
    let result = airfrog.ota_write(&image, None).await;
    assert!(
        matches!(result, Err(AirfrogError::ImageInvalid)),
        "{result:?}"
    );
    drop(airfrog);
    assert_eq!(f.finish().device.ota_image, None);
}

/// The test release key's private half.
const SECRET: [u8; 32] = [9; 32];

/// A fake whose firmware has the test release key, over `interface`.
fn keyed(interface: awp::Interface) -> Config {
    Config {
        interface,
        device: Device {
            release_keys: vec![[1; 32], airfrog_fake::public_key(&SECRET)],
            manifest_url: "https://example.org/manifest.json".to_string(),
            ..Device::default()
        },
        ..Config::default()
    }
}

#[tokio::test]
async fn hello_reports_the_interface_release_keys_and_manifest_address() {
    for (interface, expected) in [
        (awp::Interface::STATION, Interface::Station),
        (awp::Interface::AP, Interface::Ap),
        (awp::Interface::AP_FIRST_SETUP, Interface::ApFirstSetup),
        (awp::Interface::AP_BUTTON, Interface::ApButton),
        (awp::Interface(9), Interface::Other(9)),
    ] {
        let f = fake(keyed(interface));
        let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
        assert_eq!(airfrog.interface(), expected);
        assert_eq!(
            airfrog.release_keys(),
            [[1; 32], airfrog_fake::public_key(&SECRET)]
        );
        assert_eq!(airfrog.manifest_url(), "https://example.org/manifest.json");
    }
}

#[tokio::test]
async fn login_fails_below_100000_iterations_without_sending_login() {
    let f = fake(Config {
        password: Some("Frogs123".to_string()),
        iterations: 99_999,
        ..Config::default()
    });
    let e = Airfrog::connect(f.host(), Some("Frogs123"))
        .await
        .unwrap_err();
    assert_eq!(e, AirfrogError::IterationsTooLow(99_999));
    assert!(f.finish().kinds().is_empty());
}

#[tokio::test]
async fn login_succeeds_at_100000_iterations() {
    let f = fake(Config {
        password: Some("Frogs123".to_string()),
        ..Config::default()
    });
    Airfrog::connect(f.host(), Some("Frogs123")).await.unwrap();
}

/// K for `password` with `salt` at the fake's iterations.
fn key_of(password: &str, salt: &[u8; 16]) -> [u8; 32] {
    let mut k = [0u8; 32];
    pbkdf2::pbkdf2_hmac::<sha2::Sha256>(password.as_bytes(), salt, 100_000, &mut k);
    k
}

/// The fake decrypts the key with the session key, so it records the new
/// password's K only if the client encrypted it as AWP specifies.
#[tokio::test]
async fn a_logged_in_set_password_encrypts_the_key() {
    let f = fake(Config {
        password: Some("Frogs123".to_string()),
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), Some("Frogs123")).await.unwrap();
    airfrog.set_password(Some("Toads456")).await.unwrap();
    drop(airfrog);
    let record = f.finish();
    let (salt, key) = record.device.passwords[0];
    assert_eq!(key, key_of("Toads456", &salt));
    assert_eq!(record.closes, [CloseCode::PASSWORD_CHANGED.0]);
    let sent = &record.received.last().unwrap().fields[..32];
    assert_ne!(sent, key, "the key was sent unencrypted");
}

#[tokio::test]
async fn a_logged_in_password_removal_encrypts_the_zero_key() {
    let f = fake(Config {
        password: Some("Frogs123".to_string()),
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), Some("Frogs123")).await.unwrap();
    airfrog.set_password(None).await.unwrap();
    drop(airfrog);
    let record = f.finish();
    assert_eq!(record.device.passwords, [([0; 16], [0; 32])]);
    assert_ne!(record.received.last().unwrap().fields[..32], [0; 32]);
}

/// Without a password there's no login, so the key is sent unencrypted.
#[tokio::test]
async fn a_first_password_is_sent_unencrypted() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    airfrog.set_password(Some("Toads456")).await.unwrap();
    drop(airfrog);
    let record = f.finish();
    let (salt, key) = record.device.passwords[0];
    assert_eq!(key, key_of("Toads456", &salt));
    assert_eq!(record.received.last().unwrap().fields[..32], key);
}

#[tokio::test]
async fn set_password_without_login_over_the_recovery_button_ap_sets_it_unencrypted() {
    let f = fake(Config {
        password: Some("Frogs123".to_string()),
        ..button()
    });
    let airfrog = Airfrog::connect_without_login(f.host()).await.unwrap();
    assert_eq!(airfrog.interface(), Interface::ApButton);
    airfrog.set_password(Some("Toads456")).await.unwrap();
    drop(airfrog);
    let record = f.finish();
    let (salt, key) = record.device.passwords[0];
    assert_eq!(key, key_of("Toads456", &salt));
    assert_eq!(record.received[0].fields[..32], key);
    assert_eq!(record.kinds(), [MessageType::AIRFROG_CMD.0]);
    assert_eq!(record.closes, [CloseCode::PASSWORD_CHANGED.0]);
}

#[tokio::test]
async fn set_password_without_login_elsewhere_is_not_permitted() {
    for interface in [
        awp::Interface::STATION,
        awp::Interface::AP,
        awp::Interface::AP_FIRST_SETUP,
    ] {
        let f = fake(Config {
            password: Some("Frogs123".to_string()),
            interface,
            ..Config::default()
        });
        let airfrog = Airfrog::connect_without_login(f.host()).await.unwrap();
        let e = airfrog.set_password(Some("Toads456")).await.unwrap_err();
        drop(airfrog);
        assert_eq!(e, AirfrogError::NotPermitted, "{interface:?}");
        assert!(f.finish().device.passwords.is_empty());
    }
}

#[tokio::test]
async fn set_wifi_ap_saves_the_ssid_and_password_over_the_access_point() {
    let f = fake(keyed(awp::Interface::AP));
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    airfrog.set_wifi_ap("frogs", "Lilypads").await.unwrap();
    drop(airfrog);
    let record = f.finish();
    assert_eq!(record.device.ap_ssid, "frogs");
    assert_eq!(record.device.ap_password, "Lilypads");
}

#[tokio::test]
async fn set_wifi_ap_over_the_station_is_not_permitted() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let e = airfrog.set_wifi_ap("frogs", "Lilypads").await.unwrap_err();
    assert_eq!(e, AirfrogError::NotPermitted);
}

#[tokio::test]
async fn set_wifi_ap_with_a_short_password_is_out_of_range() {
    let f = fake(Config {
        interface: awp::Interface::AP,
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let e = airfrog.set_wifi_ap("frogs", "short").await.unwrap_err();
    assert_eq!(e, AirfrogError::OutOfRange);
}

#[tokio::test]
async fn a_signed_update_installs_over_the_station() {
    let f = fake(keyed(awp::Interface::STATION));
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let image = versioned(5000, 1, "0.4.0");
    let signature = airfrog_fake::signature(&SECRET, &image);
    airfrog.ota_write(&image, Some(&signature)).await.unwrap();
    airfrog.ota_finish().await.unwrap();
    drop(airfrog);
    let record = f.finish();
    assert_eq!(record.device.ota_image, Some(image));
    let begin = &record.received[0].fields;
    assert_eq!(begin[36..], signature);
}

#[tokio::test]
async fn an_unsigned_update_over_the_station_is_not_permitted_at_ota_begin() {
    let f = fake(keyed(awp::Interface::STATION));
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let e = airfrog
        .ota_write(&image_of(5000, 1), None)
        .await
        .unwrap_err();
    assert_eq!(e, AirfrogError::NotPermitted);
    drop(airfrog);
    let record = f.finish();
    assert_eq!(record.received.len(), 1);
    assert_eq!(record.received[0].fields[36..], [0; 74]);
}

#[tokio::test]
async fn an_older_signed_update_is_not_permitted_except_over_the_recovery_button_ap() {
    for (interface, allowed) in [
        (awp::Interface::STATION, false),
        (awp::Interface::AP, false),
        (awp::Interface::AP_BUTTON, true),
    ] {
        let f = fake(keyed(interface));
        let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
        let image = versioned(5000, 1, "0.2.9");
        let signature = airfrog_fake::signature(&SECRET, &image);
        let result = airfrog.ota_write(&image, Some(&signature)).await;
        if allowed {
            result.unwrap();
        } else {
            assert_eq!(result.unwrap_err(), AirfrogError::NotPermitted);
        }
    }
}

#[tokio::test]
async fn an_update_signed_with_another_key_fails_at_ota_begin() {
    let f = fake(keyed(awp::Interface::AP_BUTTON));
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let image = image_of(5000, 1);
    let signature = airfrog_fake::signature(&[8; 32], &image);
    let e = airfrog
        .ota_write(&image, Some(&signature))
        .await
        .unwrap_err();
    assert_eq!(e, AirfrogError::SignatureInvalid);
}

#[tokio::test]
async fn an_update_whose_signature_doesnt_match_fails_at_ota_finish() {
    let f = fake(keyed(awp::Interface::STATION));
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let image = image_of(5000, 1);
    let signature = airfrog_fake::signature(&SECRET, &image_of(5001, 1));
    airfrog.ota_write(&image, Some(&signature)).await.unwrap();
    let e = airfrog.ota_finish().await.unwrap_err();
    assert_eq!(e, AirfrogError::SignatureInvalid);
    drop(airfrog);
    assert_eq!(f.finish().device.ota_image, None);
}

/// An extension image named `name` without a module.
fn extension_image(name: &str) -> Vec<u8> {
    let metadata = format!(r#"{{"name":"{name}","version":"0.1.0"}}"#);
    let head = 28 + 2 + name.len();
    let mut image = b"AFXI".to_vec();
    image.resize(28, 0);
    image[12..16].copy_from_slice(&(head as u32).to_le_bytes());
    image[16..20].copy_from_slice(&(metadata.len() as u32).to_le_bytes());
    image[20..24].copy_from_slice(&((head + metadata.len()) as u32).to_le_bytes());
    image.extend_from_slice(&(name.len() as u16).to_le_bytes());
    image.extend_from_slice(name.as_bytes());
    image.extend_from_slice(metadata.as_bytes());
    image
}

#[tokio::test]
async fn a_signed_extension_installs_over_the_station_with_its_signature_and_tab() {
    let f = fake(keyed(awp::Interface::STATION));
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let image = extension_image("hello");
    let signature = airfrog_fake::signature(&SECRET, &image);
    airfrog
        .install_extension(&image, ExtensionFlags { tab: true }, Some(&signature))
        .await
        .unwrap();
    let list = airfrog.extensions().await.unwrap();
    assert!(!list[0].unsigned);
    assert!(list[0].tab);
    drop(airfrog);
    let record = f.finish();
    let begin = &record.received[0].fields;
    assert_eq!(begin[36..38], [1, 0]);
    assert_eq!(begin[40..], signature);
}

#[tokio::test]
async fn an_unsigned_extension_installs_only_over_the_recovery_button_ap() {
    for (interface, allowed) in [
        (awp::Interface::STATION, false),
        (awp::Interface::AP, false),
        (awp::Interface::AP_FIRST_SETUP, false),
        (awp::Interface::AP_BUTTON, true),
    ] {
        let f = fake(keyed(interface));
        let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
        let result = airfrog
            .install_extension(&extension_image("hello"), ExtensionFlags::default(), None)
            .await;
        if allowed {
            result.unwrap();
            assert!(airfrog.extensions().await.unwrap()[0].unsigned);
        } else {
            assert_eq!(result.unwrap_err(), AirfrogError::NotPermitted);
        }
    }
}

#[tokio::test]
async fn an_extension_whose_signature_doesnt_match_isnt_installed() {
    let f = fake(keyed(awp::Interface::STATION));
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let image = extension_image("hello");
    let signature = airfrog_fake::signature(&SECRET, &extension_image("other"));
    let e = airfrog
        .install_extension(&image, ExtensionFlags::default(), Some(&signature))
        .await
        .unwrap_err();
    assert_eq!(e, AirfrogError::SignatureInvalid);
    assert!(airfrog.extensions().await.unwrap().is_empty());
}

#[tokio::test]
async fn fw_info_reads_the_firmware_and_the_factory_app() {
    let f = fake(Config {
        device: Device {
            sha256: [7; 32],
            commit: "abcdef12".to_string(),
            factory_version: [1, 2, 3],
            factory_commit: "34567890".to_string(),
            bootloader_commit: "4567890a".to_string(),
            ..Device::default()
        },
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let fw = airfrog.fw_info().await.unwrap();
    assert_eq!(fw.version_text(), "0.3.0");
    assert_eq!(fw.sha256, [7; 32]);
    assert_eq!(fw.commit, "abcdef12");
    assert_eq!(fw.factory_version_text(), "1.2.3");
    assert_eq!(fw.factory_commit, "34567890");
    assert_eq!(fw.bootloader_commit, "4567890a");
}

#[tokio::test]
async fn the_status_led_override_is_set_read_and_cleared() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    assert_eq!(airfrog.status_led().await.unwrap(), StatusLedMode::AUTO);
    airfrog.set_status_led(StatusLedMode::ON).await.unwrap();
    assert_eq!(airfrog.status_led().await.unwrap(), StatusLedMode::ON);
    airfrog.set_status_led(StatusLedMode::OFF).await.unwrap();
    assert_eq!(airfrog.status_led().await.unwrap(), StatusLedMode::OFF);
    airfrog.set_status_led(StatusLedMode::AUTO).await.unwrap();
    assert_eq!(airfrog.status_led().await.unwrap(), StatusLedMode::AUTO);
}

#[tokio::test]
async fn a_status_led_mode_without_a_name_is_out_of_range() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let e = airfrog.set_status_led(StatusLedMode(3)).await.unwrap_err();
    assert_eq!(e, AirfrogError::OutOfRange);
    drop(airfrog);
    assert_eq!(f.finish().device.status_led, StatusLedMode::AUTO.0);
}

#[tokio::test]
async fn locate_is_sent() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    airfrog.locate().await.unwrap();
    airfrog.locate().await.unwrap();
    drop(airfrog);
    assert_eq!(f.finish().device.locates, 2);
}

#[tokio::test]
async fn the_status_led_disabled_setting_is_saved_with_the_others() {
    let f = fake(Config {
        device: Device {
            settings_flags: awp::SettingsFlag::RECOVERY.0,
            ..Device::default()
        },
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let mut settings = airfrog.settings().await.unwrap();
    assert!(!settings.status_led_disabled);
    settings.status_led_disabled = true;
    airfrog.set_settings(&settings).await.unwrap();
    let settings = airfrog.settings().await.unwrap();
    assert!(settings.status_led_disabled && settings.recovery);
    assert_eq!(settings.other_flags, 0);
    drop(airfrog);
    assert_eq!(
        f.finish().device.settings_flags,
        awp::SettingsFlag::RECOVERY.0 | awp::SettingsFlag::STATUS_LED_DISABLED.0
    );
}

const CURRENT: RgbFlags = RgbFlags {
    current: true,
    boot: false,
};
const BOOT: RgbFlags = RgbFlags {
    current: false,
    boot: true,
};
const BOTH: RgbFlags = RgbFlags {
    current: true,
    boot: true,
};

#[tokio::test]
async fn get_rgb_reads_one_colour_off_for_each_set_at_first() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let rgb = airfrog.rgb().await.unwrap();
    assert_eq!(rgb.max_count, airfrog_fake::RGB_MAX_COUNT);
    assert_eq!(rgb.colours, [[0, 0, 0]]);
    assert_eq!(rgb.boot_colours, [[0, 0, 0]]);
}

/// The count is the most LEDs set, and LEDs after those set keep their
/// colours.
#[tokio::test]
async fn set_rgb_sets_the_first_leds_and_keeps_the_rest() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let (red, green, blue) = ([255, 0, 0], [0, 255, 0], [0, 0, 255]);
    airfrog.set_rgb(CURRENT, &[red, green, blue]).await.unwrap();
    airfrog.set_rgb(CURRENT, &[blue]).await.unwrap();
    let rgb = airfrog.rgb().await.unwrap();
    assert_eq!(rgb.colours, [blue, green, blue]);
    assert_eq!(rgb.boot_colours, [[0, 0, 0]]);
}

#[tokio::test]
async fn set_rgb_stores_the_boot_colours_only_with_boot() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let colours = [[1, 2, 3], [4, 5, 6]];
    airfrog.set_rgb(BOOT, &colours).await.unwrap();
    let rgb = airfrog.rgb().await.unwrap();
    assert_eq!(rgb.colours, [[0, 0, 0]]);
    assert_eq!(rgb.boot_colours, colours);
    airfrog.set_rgb(BOTH, &[[7, 8, 9]]).await.unwrap();
    let rgb = airfrog.rgb().await.unwrap();
    assert_eq!(rgb.colours, [[7, 8, 9]]);
    assert_eq!(rgb.boot_colours, [[7, 8, 9]]);
}

/// The boot colours are stored first, so a failure leaves the current
/// colours unchanged.
#[tokio::test]
async fn a_failure_to_store_the_boot_colours_sets_nothing() {
    for (code, error) in [
        (awp::ErrorCode::NO_SPACE, AirfrogError::NoSpace),
        (
            awp::ErrorCode::INTERNAL_ERROR,
            AirfrogError::Code(awp::ErrorCode::INTERNAL_ERROR.0),
        ),
    ] {
        let f = fake(Config {
            device: Device {
                rgb_boot_error: Some(code),
                ..Device::default()
            },
            ..Config::default()
        });
        let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
        let e = airfrog.set_rgb(BOTH, &[[1, 2, 3]]).await.unwrap_err();
        assert_eq!(e, error);
        let rgb = airfrog.rgb().await.unwrap();
        assert_eq!(rgb.colours, [[0, 0, 0]]);
        assert_eq!(rgb.boot_colours, [[0, 0, 0]]);
    }
}

#[tokio::test]
async fn set_rgb_out_of_range() {
    let f = fake(Config::default());
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    let max = usize::from(airfrog_fake::RGB_MAX_COUNT);
    for (flags, count) in [
        (RgbFlags::default(), 1),
        (CURRENT, 0),
        (BOOT, 0),
        (BOTH, 0),
        (CURRENT, max + 1),
        (BOOT, max + 1),
    ] {
        let e = airfrog
            .set_rgb(flags, &vec![[1, 1, 1]; count])
            .await
            .unwrap_err();
        assert_eq!(e, AirfrogError::OutOfRange, "{flags:?} with {count}");
    }
    // A reserved flag.
    let mut fields = 0x0005u16.to_le_bytes().to_vec();
    fields.extend_from_slice(&1u16.to_le_bytes());
    fields.extend_from_slice(&[1, 1, 1]);
    let e = airfrog
        .airfrog_cmd(awp::Command::SET_RGB.0, &fields, Duration::from_secs(1))
        .await
        .unwrap_err();
    assert_eq!(e, AirfrogError::OutOfRange);
    airfrog
        .set_rgb(CURRENT, &vec![[1, 1, 1]; max])
        .await
        .unwrap();
    assert_eq!(airfrog.rgb().await.unwrap().colours.len(), max);
}

/// A restart clears the override and sets the LEDs to the boot colours.
#[tokio::test]
async fn a_restart_clears_the_override_and_applies_the_boot_colours() {
    let f = fake(Config {
        connections: 2,
        ..Config::default()
    });
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    airfrog.set_status_led(StatusLedMode::ON).await.unwrap();
    airfrog
        .set_rgb(BOOT, &[[1, 2, 3], [4, 5, 6]])
        .await
        .unwrap();
    airfrog.set_rgb(CURRENT, &[[9; 3]; 3]).await.unwrap();
    airfrog.restart(true).await.unwrap();
    drop(airfrog);
    let airfrog = Airfrog::connect(f.host(), None).await.unwrap();
    assert_eq!(airfrog.status_led().await.unwrap(), StatusLedMode::AUTO);
    assert_eq!(airfrog.rgb().await.unwrap().colours, [[1, 2, 3], [4, 5, 6]]);
}
