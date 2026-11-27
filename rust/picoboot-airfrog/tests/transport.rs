// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! picoboot through AirfrogTarget against the fake Airfrog.

use airfrog_client::{Airfrog, Service};
use airfrog_fake::awp::{ErrorCode, MessageType};
use airfrog_fake::{Config, Fake, Fault, Target as FakeTarget};
use picoboot::cmd::PicobootCmd;
use picoboot::{Error, Picoboot, Target, Transport, TransportErrorKind};
use picoboot_airfrog::{AirfrogTarget, AirfrogTargetError};
use std::time::Duration;

const ONE_ROM: Target = Target::Custom {
    vid: 0x1209,
    pid: 0xf542,
};

fn kind(e: &Error) -> TransportErrorKind {
    match e {
        Error::Transport(t) => t.kind(),
        e => panic!("not a transport error: {e:?}"),
    }
}

fn source(e: &Error) -> &AirfrogTargetError {
    let Error::Transport(t) = e else {
        panic!("not a transport error: {e:?}")
    };
    std::error::Error::source(t)
        .and_then(|s| s.downcast_ref::<AirfrogTargetError>())
        .expect("an AirfrogTargetError")
}

async fn connect(f: &Fake) -> Airfrog {
    Airfrog::connect(f.host(), None).await.unwrap()
}

/// The RP2350 boot ROM: erase, write and read back flash.
#[tokio::test]
async fn flash_is_written_and_read_through_the_boot_rom() {
    let f = Fake::start(Config::default());
    let airfrog = connect(&f).await;
    let transport = AirfrogTarget::new(&airfrog).unwrap();
    assert_eq!(transport.service(), Service::PICOBOOT_RP2350_SWD);
    assert_eq!(transport.to_string(), format!("airfrog {}", f.host()));
    let mut picoboot = Picoboot::new(transport).unwrap();
    assert_eq!(picoboot.target(), &Target::Rp2350);

    let image: Vec<u8> = (0..8192 + 256).map(|i| (i % 251) as u8).collect();
    picoboot
        .flash_erase_and_write(picoboot::FLASH_START, &image)
        .await
        .unwrap();
    let read = picoboot
        .flash_read(picoboot::FLASH_START, image.len() as u32)
        .await
        .unwrap();
    assert_eq!(read, image);
    drop(picoboot);
    drop(airfrog);

    let record = f.finish();
    assert!(record.closes.is_empty(), "{:?}", record.closes);
    assert_eq!(
        record.flash(picoboot::FLASH_START, image.len() as u32),
        image
    );
    let writes: Vec<u32> = record
        .received
        .iter()
        .filter_map(|r| r.picoboot)
        .filter(|&(id, _)| id == 0x05)
        .map(|(_, len)| len)
        .collect();
    assert_eq!(writes, [4096, 4096, 256]);
}

#[tokio::test]
async fn the_rp2040_boot_rom_is_an_rp2040() {
    let f = Fake::start(Config {
        target: FakeTarget::rp2040_boot_rom(),
        ..Config::default()
    });
    let airfrog = connect(&f).await;
    let transport = AirfrogTarget::new(&airfrog).unwrap();
    assert_eq!(transport.target(), Some(Target::Rp2040));
}

/// Firmware's PICOBOOT doesn't have a target, so the caller provides one.
#[tokio::test]
async fn firmware_requires_with_target() {
    let f = Fake::start(Config {
        target: FakeTarget::one_rom_running(),
        ..Config::default()
    });
    let airfrog = connect(&f).await;
    let transport = AirfrogTarget::new(&airfrog).unwrap();
    assert_eq!(transport.service(), Service::PICOBOOT_ORICP);
    let e = Picoboot::new(transport.clone()).unwrap_err();
    assert!(matches!(e, Error::PicobootTargetUnknown(_)), "{e:?}");
    let mut picoboot = Picoboot::with_target(transport, ONE_ROM);
    let data = picoboot.read(0x2000_0000, 64).await.unwrap();
    assert_eq!(data, [0; 64]);
}

#[tokio::test]
async fn no_picoboot_service_while_identifying() {
    let f = Fake::start(Config {
        target: FakeTarget::identifying(),
        ..Config::default()
    });
    let airfrog = connect(&f).await;
    let e = AirfrogTarget::new(&airfrog).unwrap_err();
    assert!(
        matches!(source(&e), AirfrogTargetError::PicobootServices(s) if s.is_empty()),
        "{e:?}"
    );
}

/// Copies of a connected Picoboot share one claim.
#[tokio::test]
async fn copies_share_one_claim() {
    let f = Fake::start(Config::default());
    let airfrog = connect(&f).await;
    let mut picoboot = Picoboot::new(AirfrogTarget::new(&airfrog).unwrap()).unwrap();
    picoboot.connect().await.unwrap();
    let mut copy = picoboot.clone();
    copy.connection().unwrap().exit_xip().await.unwrap();
    drop(picoboot);
    drop(copy);
    drop(airfrog);
    assert_eq!(
        f.finish().kinds(),
        [
            MessageType::CLAIM.0,
            MessageType::TARGET_CMD.0,
            MessageType::RELEASE.0
        ]
    );
}

#[tokio::test]
async fn a_claim_held_elsewhere_is_access() {
    let f = Fake::start(Config {
        busy_claims: 1,
        ..Config::default()
    });
    let airfrog = connect(&f).await;
    let mut picoboot = Picoboot::new(AirfrogTarget::new(&airfrog).unwrap()).unwrap();
    let e = picoboot.connect().await.unwrap_err();
    assert_eq!(kind(&e), TransportErrorKind::Access);
    picoboot.connect().await.unwrap();
}

#[tokio::test]
async fn a_failed_transfer_may_have_run() {
    let f = Fake::start(Config {
        faults: vec![(0, Fault::Error(ErrorCode::TRANSFER_FAILED.0))],
        ..Config::default()
    });
    let airfrog = connect(&f).await;
    let mut picoboot = Picoboot::new(AirfrogTarget::new(&airfrog).unwrap()).unwrap();
    let conn = picoboot.connect().await.unwrap();
    let e = conn.exit_xip().await.unwrap_err();
    assert_eq!(kind(&e), TransportErrorKind::AfterSend);
}

/// A status that isn't OK arrives in the response.  The command status is
/// the same until the interface is reset.
#[tokio::test]
async fn a_rejected_command_returns_its_status() {
    let f = Fake::start(Config {
        faults: vec![(0, Fault::Status(airfrog_fake::STATUS_INVALID_ADDRESS))],
        ..Config::default()
    });
    let airfrog = connect(&f).await;
    let mut picoboot = Picoboot::new(AirfrogTarget::new(&airfrog).unwrap()).unwrap();
    let conn = picoboot.connect().await.unwrap();
    let e = conn.read(0x2000_0000, 16).await.unwrap_err();
    let Error::PicobootCmdFailure(Target::Rp2350, status) = e else {
        panic!("{e:?}")
    };
    assert_eq!(
        status.raw_status_code(),
        airfrog_fake::STATUS_INVALID_ADDRESS
    );
    let status = conn.get_command_status().await.unwrap();
    assert_eq!(
        status.raw_status_code(),
        airfrog_fake::STATUS_INVALID_ADDRESS
    );
    conn.reset_interface().await.unwrap();
    assert!(conn.get_command_status().await.unwrap().is_ok());
}

/// After a reboot the transport's service is gone, so a command fails
/// without being sent.  A new transport uses the boot ROM.
#[tokio::test]
async fn a_reboot_ends_the_transports_service() {
    let f = Fake::start(Config {
        target: FakeTarget::one_rom_running(),
        ..Config::default()
    });
    let airfrog = connect(&f).await;
    let mut picoboot = Picoboot::with_target(AirfrogTarget::new(&airfrog).unwrap(), ONE_ROM);
    picoboot
        .reboot(
            picoboot::RebootType::Bootsel {
                disable_msd: true,
                disable_picoboot: false,
            },
            Duration::from_millis(10),
        )
        .await
        .unwrap();

    let found = airfrog
        .wait_for_target(Duration::from_secs(1), |t| {
            t.identified() && t.offers(Service::PICOBOOT_RP2350_SWD)
        })
        .await
        .unwrap();
    assert!(found.is_some());

    let e = picoboot.read(0x2000_0000, 16).await.unwrap_err();
    assert_eq!(kind(&e), TransportErrorKind::Other);
    assert!(
        matches!(source(&e), AirfrogTargetError::NotListed(..)),
        "{e:?}"
    );

    let mut picoboot = Picoboot::new(AirfrogTarget::new(&airfrog).unwrap()).unwrap();
    picoboot.read(0x2000_0000, 16).await.unwrap();
}

#[tokio::test]
async fn a_closed_transport_is_closed() {
    let f = Fake::start(Config::default());
    let airfrog = connect(&f).await;
    let transport = AirfrogTarget::new(&airfrog).unwrap();
    let e = transport
        .command_status(&picoboot::Timeouts::default())
        .await
        .unwrap_err();
    assert_eq!(kind(&e), TransportErrorKind::Closed);
}

/// The target takes 0.4 s to erase each 64 KB, so a 2 MB erase takes 12.8 s, longer than
/// the 5 s of a command.  The library sends it as 64 KB commands.
#[tokio::test]
async fn a_long_erase_is_sent_in_commands_that_finish() {
    let f = Fake::start(Config {
        erase_block_ms: 400,
        ..Config::default()
    });
    let airfrog = connect(&f).await;
    let mut picoboot = Picoboot::new(AirfrogTarget::new(&airfrog).unwrap()).unwrap();
    let image = vec![0x5Au8; 2 << 20];
    picoboot
        .flash_erase_and_write(picoboot::FLASH_START, &image)
        .await
        .unwrap();

    // One command for all 2 MB doesn't finish.
    let connection = picoboot.connection().unwrap();
    let whole = PicobootCmd::flash_erase(picoboot::FLASH_START, 2 << 20);
    let e = connection.send_cmd(whole, None).await.unwrap_err();
    assert_eq!(kind(&e), TransportErrorKind::AfterSend);
    assert!(matches!(source(&e), AirfrogTargetError::Airfrog(_)));
    drop(picoboot);
    drop(airfrog);

    let record = f.finish();
    let erases = record
        .received
        .iter()
        .filter(|r| r.picoboot.is_some_and(|(id, _)| id == 0x03))
        .count();
    assert_eq!(erases, 33);
}
