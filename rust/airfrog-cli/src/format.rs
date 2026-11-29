// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! How values are displayed.

use crate::{Console, Context};

/// Displays `line` only with `--verbose`.
pub(crate) fn verbose_line(ctx: &mut Context<'_>, line: &str) {
    if ctx.verbose {
        ctx.console.line(line);
    }
}

/// Displays `title`, then each row as `  Label: value` with the values
/// aligned.
pub(crate) fn block(console: &mut dyn Console, title: &str, rows: &[(&str, String)]) {
    console.line(title);
    let width = rows.iter().map(|(label, _)| label.len()).max().unwrap_or(0) + 1;
    for (label, value) in rows {
        console.line(&format!("  {:<width$} {value}", format!("{label}:")));
    }
}

/// A list's items joined with ", ".
pub(crate) fn joined<S: AsRef<str>>(items: &[S]) -> String {
    items
        .iter()
        .map(AsRef::as_ref)
        .collect::<Vec<_>>()
        .join(", ")
}
