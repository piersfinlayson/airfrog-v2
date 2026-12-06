// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! `airfrog wifi`, `ap-mode`, `hostname`, `password`, `host-alias` and
//! `authorised-website`.

use std::net::Ipv4Addr;
use std::time::{Duration, Instant};

use airfrog_client::{
    AirfrogError, Interface, ScanState, Security, SetWifiSta, StaReason, StaState, StaticIp,
};

use crate::args::{
    ApModeUpdateArgs, HostAliasItemArgs, HostnameUpdateArgs, PasswordSetArgs, WebsiteArgs,
    WifiJoinArgs, WifiUpdateArgs, ap_password_valid, wifi_password_invalid,
};
use crate::format::{block, verbose_line};
use crate::schema::{PASSWORD_MIN, text};
use crate::select::{Session, connect, connect_without_login};
use crate::{Context, Error};

/// How often a running scan is read.
const SCAN_POLL: Duration = Duration::from_millis(500);

/// The longest a scan may take.
const SCAN_LIMIT: Duration = Duration::from_secs(20);

fn on_off(on: bool) -> String {
    if on { text::wifi::ON } else { text::wifi::OFF }.to_string()
}

/// An address, or "-" for 0.0.0.0.
fn address(ip: Ipv4Addr) -> String {
    if ip.is_unspecified() {
        text::wifi::NONE.to_string()
    } else {
        ip.to_string()
    }
}

pub(crate) async fn cmd_wifi_inspect(ctx: &mut Context<'_>) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let sta = s.airfrog.wifi_sta().await.map_err(|e| s.fail(e))?;
    let hw = s.airfrog.hw_info().await.map_err(|e| s.fail(e))?;
    let settings = s.airfrog.settings().await.map_err(|e| s.fail(e))?;

    let connected = sta.state == StaState::Connected;
    let state = match sta.state {
        StaState::Connected => text::wifi::CONNECTED,
        StaState::Connecting => text::wifi::CONNECTING,
        StaState::Failed => match sta.reason {
            StaReason::NetworkNotFound => text::wifi::NETWORK_NOT_FOUND,
            StaReason::WrongPassword => text::wifi::WRONG_PASSWORD,
            _ => text::wifi::FAILED,
        },
        _ if sta.ssid.is_empty() => text::wifi::NOT_SET,
        _ => text::wifi::NOT_CONNECTED,
    };
    let none = || text::wifi::NONE.to_string();
    let ssid = if sta.ssid.is_empty() {
        none()
    } else {
        sta.ssid.clone()
    };
    let mut rows = vec![(text::wifi::NETWORK, ssid)];
    if connected {
        rows.extend([
            (text::wifi::SIGNAL, text::wifi::dbm(sta.rssi)),
            (text::wifi::IP_ADDRESS, sta.ipv4.to_string()),
            (text::wifi::SUBNET_MASK, sta.netmask.to_string()),
            (text::wifi::GATEWAY, address(sta.gateway)),
            (text::wifi::DNS_SERVER, address(sta.dns)),
        ]);
    }
    if !sta.ssid.is_empty() {
        let assignment = if sta.static_ip {
            text::wifi::MANUAL
        } else {
            text::wifi::AUTOMATIC_DHCP
        };
        rows.push((text::wifi::IP_ASSIGNMENT, assignment.to_string()));
    }
    if connected {
        let ipv6 = if sta.ipv6.is_unspecified() {
            none()
        } else {
            sta.ipv6.to_string()
        };
        rows.push((text::wifi::IPV6_ADDRESS, ipv6));
    }
    let mac = hw.mac.map(|b| format!("{b:02X}")).join(":");
    rows.extend([
        (text::wifi::MAC_ADDRESS, mac),
        (text::wifi::POWER_SAVE, on_off(settings.wifi_power_save)),
        (
            text::wifi::RESCAN_INTERVAL,
            text::wifi::seconds(settings.wifi_rescan_s),
        ),
        (
            text::wifi::RESCAN_THRESHOLD,
            text::wifi::db(settings.wifi_rescan_db),
        ),
    ]);
    block(ctx.console, &text::wifi::state(state), &rows);
    Ok(())
}

pub(crate) async fn cmd_wifi_update(
    ctx: &mut Context<'_>,
    args: &WifiUpdateArgs,
) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let mut settings = s.airfrog.settings().await.map_err(|e| s.fail(e))?;
    if let Some(on) = args.wifi_power_save {
        settings.wifi_power_save = on;
    }
    if let Some(interval) = args.rescan_interval {
        settings.wifi_rescan_s = interval;
    }
    if let Some(threshold) = args.rescan_threshold {
        settings.wifi_rescan_db = threshold;
    }
    s.airfrog
        .set_settings(&settings)
        .await
        .map_err(|e| s.fail(e))?;
    verbose_line(ctx, text::wifi::SAVED);
    Ok(())
}

pub(crate) async fn cmd_wifi_scan(ctx: &mut Context<'_>) -> Result<(), Error> {
    let mut s = connect(ctx).await?;
    ctx.console.line(text::wifi::SCANNING);
    let deadline = Instant::now() + SCAN_LIMIT;
    let mut result = s.airfrog.wifi_scan(true).await.map_err(|e| s.fail(e))?;
    while result.0 == ScanState::Scanning && Instant::now() < deadline {
        tokio::time::sleep(SCAN_POLL).await;
        result = match s.airfrog.wifi_scan(false).await {
            Ok(result) => result,
            // A scan can drop AP mode's stations, so the connection is
            // opened again until the scan's limit, as in the Airfrog UI.
            Err(e) if s.airfrog.is_closed() && ctx.serial_adapter.is_none() => {
                log::debug!("Connection closed during the scan: {e}");
                match airfrog_client::Airfrog::connect(&s.host, ctx.airfrog_password.as_deref())
                    .await
                {
                    Ok(airfrog) => {
                        ctx.manifests.check(&airfrog, &s.host)?;
                        s.airfrog = airfrog;
                    }
                    Err(e) => log::debug!("Reconnecting during the scan: {e}"),
                }
                (ScanState::Scanning, Vec::new())
            }
            Err(e) => return Err(s.fail(e)),
        };
    }
    let (state, networks) = result;
    if state != ScanState::Done {
        return Err(Error::message(text::wifi::SCAN_FAILED));
    }
    if networks.is_empty() {
        ctx.console.line(text::wifi::NO_NETWORKS);
        return Ok(());
    }
    ctx.console.line(&text::wifi::found(networks.len()));
    for n in networks {
        let signal = text::wifi::dbm(n.rssi);
        ctx.console.line(&match n.security {
            Security::Open => text::wifi::network_row(&n.ssid, &signal),
            Security::Password => {
                text::wifi::network_row_note(&n.ssid, &signal, text::wifi::PASSWORD_PROTECTED)
            }
            Security::Unsupported => {
                text::wifi::network_row_note(&n.ssid, &signal, text::wifi::NOT_SUPPORTED)
            }
        });
    }
    Ok(())
}

/// The password of the network `ssid`: `provided`, or prompted for.
pub(crate) fn wifi_password(
    ctx: &mut Context<'_>,
    ssid: &str,
    provided: Option<&str>,
) -> Result<String, Error> {
    if let Some(p) = provided {
        return Ok(p.to_string());
    }
    let prompt = text::wifi::password_prompt(ssid);
    let password = ctx
        .console
        .read_hidden(&prompt)?
        .ok_or_else(|| Error::message(text::wifi::PASSWORD_REQUIRED))?;
    match wifi_password_invalid(&password) {
        Some(reason) => Err(Error::message(text::wifi::invalid_password(&reason))),
        None => Ok(password),
    }
}

pub(crate) async fn cmd_wifi_join(ctx: &mut Context<'_>, args: &WifiJoinArgs) -> Result<(), Error> {
    let ssid = &args.wifi_ssid;
    let static_ip = args
        .ip_address
        .zip(args.subnet_mask)
        .map(|(address, netmask)| StaticIp {
            address,
            netmask,
            gateway: args.gateway.unwrap_or(Ipv4Addr::UNSPECIFIED),
            dns: args.dns_server.unwrap_or(Ipv4Addr::UNSPECIFIED),
        });
    let password = if args.retain_wifi_password {
        None
    } else {
        Some(wifi_password(ctx, ssid, args.wifi_password.as_deref())?)
    };
    let s = connect(ctx).await?;
    s.airfrog
        .set_wifi_sta(&SetWifiSta {
            ssid: ssid.clone(),
            password,
            static_ip,
        })
        .await
        .map_err(|e| match e {
            AirfrogError::NotPermitted => {
                Error::message(text::wifi::airfrog_password_first(ctx.cli))
            }
            e => s.fail(e),
        })?;
    ctx.console.line(&text::wifi::joining(ssid));
    Ok(())
}

pub(crate) async fn cmd_ap_inspect(ctx: &mut Context<'_>) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let ap = s.airfrog.wifi_ap().await.map_err(|e| s.fail(e))?;
    if !ap.on {
        ctx.console.line(&text::ap_mode::state(text::wifi::OFF));
        return Ok(());
    }
    block(
        ctx.console,
        &text::ap_mode::state(text::wifi::ON),
        &[
            (text::wifi::NETWORK, ap.ssid),
            (text::wifi::IP_ADDRESS, ap.ipv4.to_string()),
            (text::ap_mode::CONNECTED_DEVICES, ap.stations.to_string()),
        ],
    );
    Ok(())
}

pub(crate) async fn cmd_ap_off(ctx: &mut Context<'_>) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let ap = s.airfrog.wifi_ap().await.map_err(|e| s.fail(e))?;
    if !ap.on {
        ctx.console.line(&text::ap_mode::state(text::wifi::OFF));
        return Ok(());
    }
    let sta = s.airfrog.wifi_sta().await.map_err(|e| s.fail(e))?;
    if sta.state != StaState::Connected {
        return Err(Error::message(text::ap_mode::NOT_JOINED));
    }
    s.airfrog.wifi_ap_stop().await.map_err(|e| s.fail(e))?;
    verbose_line(ctx, text::ap_mode::STOPPED);
    Ok(())
}

/// The AP's new password: `provided`, or prompted for twice.
fn ap_password(ctx: &mut Context<'_>, provided: Option<&str>) -> Result<String, Error> {
    let invalid = || Error::message(text::ap_mode::INVALID_PASSWORD);
    if let Some(p) = provided {
        return ap_password_valid(p)
            .then(|| p.to_string())
            .ok_or_else(invalid);
    }
    let required = || Error::message(text::ap_mode::PASSWORD_REQUIRED);
    let first = ctx
        .console
        .read_hidden(text::ap_mode::PASSWORD_PROMPT)?
        .ok_or_else(required)?;
    if !ap_password_valid(&first) {
        return Err(invalid());
    }
    let second = ctx
        .console
        .read_hidden(text::ap_mode::CONFIRM_PROMPT)?
        .ok_or_else(required)?;
    if first != second {
        return Err(Error::message(text::password::NOT_MATCHING));
    }
    Ok(first)
}

/// `ap-mode update`.  Without `--password` the interface is checked first,
/// then the password is prompted for with the connection closed, as
/// Airfrog closes a connection that is silent too long.
pub(crate) async fn cmd_ap_update(
    ctx: &mut Context<'_>,
    args: &ApModeUpdateArgs,
) -> Result<(), Error> {
    if args.password.is_none() {
        let first = connect(ctx).await?;
        let over_ap = matches!(
            first.airfrog.interface(),
            Interface::Ap | Interface::ApFirstSetup | Interface::ApButton
        );
        if !over_ap {
            return Err(Error::message(text::ap_mode::NOT_PERMITTED));
        }
    }
    let password = ap_password(ctx, args.password.as_deref())?;
    let s = connect(ctx).await?;
    s.airfrog
        .set_wifi_ap(&args.ssid, &password)
        .await
        .map_err(|e| match e {
            AirfrogError::NotPermitted => Error::message(text::ap_mode::NOT_PERMITTED),
            e => s.fail(e),
        })?;
    ctx.console.line(text::ap_mode::SAVED);
    Ok(())
}

pub(crate) async fn cmd_hostname_update(
    ctx: &mut Context<'_>,
    args: &HostnameUpdateArgs,
) -> Result<(), Error> {
    let s = connect(ctx).await?;
    let user = s
        .airfrog
        .lookup_hostname(&args.hostname)
        .await
        .map_err(|e| s.fail(e))?;
    if let (Some(address), false) = (user, args.force) {
        return Err(Error::message(text::hostname::in_use(
            &args.hostname,
            &address.to_string(),
        )));
    }
    s.airfrog
        .set_hostname(&args.hostname)
        .await
        .map_err(|e| s.fail(e))?;
    ctx.console.line(&match user {
        Some(address) => text::hostname::changed_in_use(&args.hostname, &address.to_string()),
        None => text::hostname::changed(&args.hostname),
    });
    Ok(())
}

/// Whether `password` follows the password rule, `text::password::RULE`: at
/// least `PASSWORD_MIN` characters, including an upper case letter, a lower
/// case letter and a number.
pub(crate) fn follows_rule(password: &str) -> bool {
    password.chars().count() >= PASSWORD_MIN
        && password.chars().any(char::is_uppercase)
        && password.chars().any(char::is_lowercase)
        && password.chars().any(char::is_numeric)
}

/// Fails unless `password` follows the password rule.
pub(crate) fn check_rule(password: &str) -> Result<(), Error> {
    if follows_rule(password) {
        Ok(())
    } else {
        Err(Error::message(text::password::WEAK))
    }
}

/// The new password: `--new-password`, or prompted for twice after the
/// password rule.  Fails unless it follows the rule.
fn new_password(ctx: &mut Context<'_>, args: &PasswordSetArgs) -> Result<String, Error> {
    if let Some(p) = &args.new_password {
        check_rule(p)?;
        return Ok(p.clone());
    }
    ctx.console.line(text::password::RULE);
    let required = || Error::message(text::password::REQUIRED);
    let first = ctx
        .console
        .read_hidden(text::password::NEW_PROMPT)?
        .filter(|p| !p.is_empty())
        .ok_or_else(required)?;
    check_rule(&first)?;
    let second = ctx
        .console
        .read_hidden(text::password::CONFIRM_PROMPT)?
        .ok_or_else(required)?;
    if first != second {
        return Err(Error::message(text::password::NOT_MATCHING));
    }
    Ok(first)
}

/// `password reset`: a new password without logging in, which Airfrog allows
/// only over the AP started with the recovery button.  The password is
/// prompted for before connecting, as Airfrog closes a connection that
/// doesn't log in.
pub(crate) async fn cmd_password_reset(
    ctx: &mut Context<'_>,
    args: &PasswordSetArgs,
) -> Result<(), Error> {
    let not_permitted = || Error::message(text::password::RESET_NOT_PERMITTED);
    // The interface is checked before the password is prompted for, then
    // again on the connection that sends it, as Airfrog closes a connection
    // that doesn't log in in time.
    let first = connect_without_login(ctx).await?;
    if first.airfrog.interface() != Interface::ApButton {
        return Err(not_permitted());
    }
    drop(first);
    let password = new_password(ctx, args)?;
    let s = connect_without_login(ctx).await?;
    if s.airfrog.interface() != Interface::ApButton {
        return Err(not_permitted());
    }
    s.airfrog
        .set_password(Some(&password))
        .await
        .map_err(|e| match e {
            AirfrogError::NotPermitted => not_permitted(),
            e => s.fail(e),
        })?;
    verbose_line(ctx, text::password::SET);
    Ok(())
}

/// `password set`, or `password update` where `update`.
pub(crate) async fn cmd_password_set(
    ctx: &mut Context<'_>,
    args: &PasswordSetArgs,
    update: bool,
) -> Result<(), Error> {
    let s = connect(ctx).await?;
    if s.airfrog.has_password() && !update {
        return Err(Error::message(text::password::already_set(ctx.cli)));
    }
    if !s.airfrog.has_password() && update {
        return Err(Error::message(text::password::not_set(ctx.cli)));
    }
    let password = new_password(ctx, args)?;
    s.airfrog
        .set_password(Some(&password))
        .await
        .map_err(|e| s.fail(e))?;
    verbose_line(ctx, text::password::SET);
    Ok(())
}

pub(crate) async fn cmd_password_remove(ctx: &mut Context<'_>) -> Result<(), Error> {
    let s = connect(ctx).await?;
    if !s.airfrog.has_password() {
        return Err(Error::message(text::password::not_set(ctx.cli)));
    }
    if !ctx.console.confirm(text::password::CONFIRM_REMOVE)? {
        ctx.console.line(text::prompt::ABORTED);
        return Ok(());
    }
    s.airfrog.set_password(None).await.map_err(|e| s.fail(e))?;
    verbose_line(ctx, text::password::REMOVED);
    Ok(())
}

pub(crate) async fn cmd_host_alias_list(ctx: &mut Context<'_>) -> Result<(), Error> {
    let s = connect(ctx).await?;
    for alias in s.airfrog.host_aliases().await.map_err(|e| s.fail(e))? {
        ctx.console.line(&alias);
    }
    Ok(())
}

/// `host-alias add`, or `remove` without `add`.
pub(crate) async fn cmd_host_alias(
    ctx: &mut Context<'_>,
    args: &HostAliasItemArgs,
    add: bool,
) -> Result<(), Error> {
    let s = connect(ctx).await?;
    host_alias(ctx, &s, &args.host_alias, add).await
}

/// Adds `alias`, or removes it without `add`.
pub(crate) async fn host_alias(
    ctx: &mut Context<'_>,
    s: &Session,
    alias: &str,
    add: bool,
) -> Result<(), Error> {
    let result = if add {
        s.airfrog.add_host_alias(alias).await
    } else {
        s.airfrog.remove_host_alias(alias).await
    };
    match result {
        Ok(()) if add => verbose_line(ctx, &text::host_alias::added(alias)),
        Ok(()) => verbose_line(ctx, &text::host_alias::removed(alias)),
        Err(e) if e.exists() => return Err(Error::message(text::host_alias::exists(alias))),
        Err(e) if e.no_entry() => {
            return Err(Error::message(text::host_alias::not_present(alias)));
        }
        Err(AirfrogError::NoSpace) => return Err(Error::message(text::host_alias::TOO_MANY)),
        Err(e) => return Err(s.fail(e)),
    }
    Ok(())
}

/// A website as the Authorised websites card reads it: https:// when
/// typed without a scheme, the host in lower case, without the scheme's
/// default port.  `None` when it isn't a website.
pub(crate) fn website(typed: &str) -> Option<String> {
    let typed = typed.trim();
    let with_scheme = if typed.contains("://") {
        typed.to_string()
    } else {
        format!("https://{typed}")
    };
    let url = url::Url::parse(&with_scheme).ok()?;
    let host = url.host_str()?;
    let host_valid = host.starts_with('[')
        || (host.len() <= airfrog_client::HOST_ALIAS_MAX
            && host.split('.').all(|l| {
                !l.is_empty()
                    && l.len() <= airfrog_client::LABEL_MAX
                    && l.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'-')
            }));
    let origin = url.origin().ascii_serialization();
    (matches!(url.scheme(), "http" | "https")
        && host_valid
        && url.username().is_empty()
        && url.password().is_none()
        && url.path() == "/"
        && url.query().is_none()
        && url.fragment().is_none()
        && !typed.ends_with(['?', '#'])
        && origin.len() <= airfrog_client::AUTHORISED_WEBSITE_MAX)
        .then_some(origin)
}

/// A website as the System tab displays it: the host for https, otherwise
/// the full address.
pub(crate) fn site_name(website: &str) -> String {
    match website.strip_prefix("https://") {
        Some(host) => host.to_string(),
        None => website.to_string(),
    }
}

pub(crate) async fn cmd_website_list(ctx: &mut Context<'_>) -> Result<(), Error> {
    let s = connect(ctx).await?;
    for website in s
        .airfrog
        .authorised_websites()
        .await
        .map_err(|e| s.fail(e))?
    {
        ctx.console.line(&site_name(&website));
    }
    Ok(())
}

/// `authorised-website add`, or `remove` without `add`.
pub(crate) async fn cmd_website(
    ctx: &mut Context<'_>,
    args: &WebsiteArgs,
    add: bool,
) -> Result<(), Error> {
    let website = website(&args.website)
        .ok_or_else(|| Error::message(text::website::invalid(args.website.trim())))?;
    let s = connect(ctx).await?;
    authorised_website(ctx, &s, &website, add).await
}

/// Adds `website`, or removes it without `add`.
pub(crate) async fn authorised_website(
    ctx: &mut Context<'_>,
    s: &Session,
    website: &str,
    add: bool,
) -> Result<(), Error> {
    let site = site_name(website);
    let result = if add {
        s.airfrog.add_authorised_website(website).await
    } else {
        s.airfrog.remove_authorised_website(website).await
    };
    match result {
        Ok(()) if add => verbose_line(ctx, &text::website::added(&site)),
        Ok(()) => verbose_line(ctx, &text::website::removed(&site)),
        Err(AirfrogError::OutOfRange) => {
            return Err(Error::message(text::website::invalid(&site)));
        }
        Err(e) if e.exists() => return Err(Error::message(text::website::exists(&site))),
        Err(e) if e.no_entry() => {
            return Err(Error::message(text::website::not_authorised(&site)));
        }
        Err(AirfrogError::NoSpace) => return Err(Error::message(text::website::TOO_MANY)),
        Err(e) => return Err(s.fail(e)),
    }
    Ok(())
}
