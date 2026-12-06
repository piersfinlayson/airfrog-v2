// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! Finding, selecting and connecting to an Airfrog.

use std::net::Ipv4Addr;
use std::time::{Duration, Instant};

use airfrog_client::{Airfrog, AirfrogError, FoundAirfrog};

use crate::schema::text;
use crate::{Context, Error};

/// How long mDNS listens for Airfrogs.
pub const DISCOVERY_TIME: Duration = Duration::from_secs(3);

/// How long mDNS waits for the device that uses a clashing Airfrog's
/// configured hostname.
const RESOLVE_TIME: Duration = Duration::from_secs(1);

/// The Airfrogs on the local network.
fn discover() -> Result<Vec<FoundAirfrog>, Error> {
    airfrog_client::discover(DISCOVERY_TIME).map_err(|e| Error::message(e.to_string()))
}

/// The configured hostname of an Airfrog that uses another hostname because
/// another device uses its configured one.
pub(crate) fn clash(f: &FoundAirfrog) -> Option<&str> {
    let configured = f.configured_hostname.as_deref()?;
    let name = f.hostname.strip_suffix(".local").unwrap_or(&f.hostname);
    (!name.eq_ignore_ascii_case(configured)).then_some(configured)
}

pub(crate) async fn cmd_scan(ctx: &mut Context<'_>) -> Result<(), Error> {
    ctx.console.line(text::scan::SCANNING);
    let found = discover()?;
    let resolve = |configured: &str| {
        airfrog_client::resolve_hostname(configured, RESOLVE_TIME)
            .map_err(|e| Error::message(e.to_string()))
    };
    for line in scan_lines(&found, ctx.verbose, resolve)? {
        ctx.console.line(&line);
    }
    Ok(())
}

/// The lines `scan` displays for `found`, after "Scanning the network ...".
/// With `verbose`, `resolve` looks up a clashing Airfrog's configured
/// hostname.
pub(crate) fn scan_lines(
    found: &[FoundAirfrog],
    verbose: bool,
    mut resolve: impl FnMut(&str) -> Result<Option<Ipv4Addr>, Error>,
) -> Result<Vec<String>, Error> {
    if found.is_empty() {
        return Ok(vec![text::scan::NONE.to_string()]);
    }
    let mut lines = vec![text::scan::found(found.len())];
    for f in found {
        let address = f.address.to_string();
        let Some(configured) = clash(f) else {
            lines.push(text::scan::row(&f.hostname, &address));
            continue;
        };
        lines.push(text::scan::clash_row(&f.hostname, &address, configured));
        if !verbose {
            continue;
        }
        if let Some(user) = resolve(configured)? {
            lines.push(text::scan::clash_user(configured, &user.to_string()));
        }
    }
    Ok(lines)
}

/// The host of the Airfrog `--airfrog` selects, or the address of the only
/// Airfrog mDNS finds, which a host without mDNS name resolution reaches.
pub(crate) fn host(ctx: &Context<'_>) -> Result<String, Error> {
    if let Some(host) = &ctx.airfrog {
        return Ok(host.clone());
    }
    let found = discover()?;
    match found.as_slice() {
        [] => Err(Error::message(text::select::none(ctx.cli))),
        [one] => Ok(one.address.to_string()),
        many => {
            let names: Vec<String> = many.iter().map(|f| f.hostname.clone()).collect();
            Err(Error::message(text::select::multiple(&names.join(", "))))
        }
    }
}

/// The selected Airfrog's password: `--airfrog-password`, or prompted for.
/// Airfrog closes a connection that hasn't logged in soon after HELLO, so the
/// prompt is displayed without a connection open.
fn ask_password(ctx: &mut Context<'_>, host: &str) -> Result<String, Error> {
    match ctx
        .console
        .read_hidden(&text::select::password_prompt(host))?
    {
        Some(password) if !password.is_empty() => Ok(password),
        Some(_) => Err(Error::message(text::select::PASSWORD_NOT_ENTERED)),
        None if ctx.console.interactive() => {
            Err(Error::message(text::select::PASSWORD_NOT_ENTERED))
        }
        None => Err(Error::PasswordRequired(host.to_string())),
    }
}

/// A connection to the selected Airfrog, logged in, whose manifest address
/// and release keys match this CLI's.  HELLO is checked on a connection that
/// doesn't log in, before the password is prompted for or sent.  The
/// password, once known, is kept in `ctx` for a later connection.
pub(crate) async fn connect(ctx: &mut Context<'_>) -> Result<Session, Error> {
    let first = connect_without_login(ctx).await?;
    if ctx.serial_adapter.is_some() || !first.airfrog.has_password() {
        return Ok(first);
    }
    let host = first.host;
    // The password is prompted for with the connection closed.
    drop(first.airfrog);
    let password = match ctx.airfrog_password.clone() {
        Some(password) => password,
        None => ask_password(ctx, &host)?,
    };
    let airfrog = Airfrog::connect(&host, Some(&password))
        .await
        .map_err(|e| Error::airfrog(&host, e))?;
    ctx.manifests.check(&airfrog, &host)?;
    ctx.airfrog_password = Some(password);
    Ok(Session { host, airfrog })
}

/// A connection to the selected Airfrog without logging in, checked as
/// [`connect()`] checks it.
pub(crate) async fn connect_without_login(ctx: &mut Context<'_>) -> Result<Session, Error> {
    let s = match &ctx.serial_adapter {
        Some(port) => {
            crate::serial::check_conflict(ctx)?;
            crate::serial::connect(port).await?
        }
        None => {
            let host = host(ctx)?;
            let airfrog = Airfrog::connect_without_login(&host)
                .await
                .map_err(|e| Error::airfrog(&host, e))?;
            Session { host, airfrog }
        }
    };
    ctx.manifests.check(&s.airfrog, &s.host)?;
    Ok(s)
}

/// A connection to Airfrog and the host it was opened with.
pub(crate) struct Session {
    pub host: String,
    pub airfrog: Airfrog,
}

impl Session {
    /// The error for `e`, a failure of this Airfrog.
    pub fn fail(&self, e: AirfrogError) -> Error {
        Error::airfrog(&self.host, e)
    }
}

/// How long Airfrog takes to restart and accept a connection, at most.
const RESTART_TIME: Duration = Duration::from_secs(90);

/// How often a restarting Airfrog is tried.
const RETRY: Duration = Duration::from_secs(2);

/// A new connection to `host` once Airfrog has restarted, with the password
/// in `ctx`, to confirm the firmware just installed.  Its manifest address
/// and release keys aren't checked, so firmware with another manifest address or other release keys is
/// confirmed.  `None` when Airfrog doesn't respond in time.
pub(crate) async fn reconnect(ctx: &Context<'_>, host: &str) -> Option<Airfrog> {
    let deadline = Instant::now() + RESTART_TIME;
    // Airfrog closes its connections before it restarts.
    tokio::time::sleep(RETRY).await;
    while Instant::now() < deadline {
        match Airfrog::connect(host, ctx.airfrog_password.as_deref()).await {
            Ok(airfrog) => return Some(airfrog),
            Err(e) => log::debug!("Airfrog not back yet: {e}"),
        }
        tokio::time::sleep(RETRY).await;
    }
    None
}
