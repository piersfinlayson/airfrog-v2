// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

use std::io::{IsTerminal, Write};

use crossterm::event::{self, Event, KeyCode, KeyEventKind, KeyModifiers};
use crossterm::terminal;

use crate::Error;
use crate::schema::text;

/// Where a command's output goes and its input comes from.
pub trait Console {
    /// Displays a line.
    fn line(&mut self, line: &str);

    /// Displays `prompt` and reads a line without displaying it.  `None`
    /// without a terminal, or when the user pressed Escape or Ctrl-C.
    fn read_hidden(&mut self, prompt: &str) -> Result<Option<String>, Error>;

    /// Displays `text` without ending the line.
    fn text(&mut self, text: &str);

    /// Reads a key press made after the call, in lower case.  `None` without
    /// a terminal, and `q` for Ctrl-C.
    fn read_key(&mut self) -> Result<Option<char>, Error>;

    /// Whether a terminal is there to prompt on.
    fn interactive(&self) -> bool;

    /// Displays `question` and reads a yes or no, as `onerom` does.
    fn confirm(&mut self, question: &str) -> Result<bool, Error>;
}

/// The process's terminal: stdout, and stdin for prompts.
pub struct Terminal {
    /// `--yes`: every confirmation is answered yes.
    pub yes: bool,
}

fn io(e: std::io::Error) -> Error {
    Error::message(e.to_string())
}

impl Console for Terminal {
    fn line(&mut self, line: &str) {
        println!("{line}");
    }

    fn text(&mut self, text: &str) {
        print!("{text}");
        let _ = std::io::stdout().flush();
    }

    fn interactive(&self) -> bool {
        std::io::stdin().is_terminal()
    }

    fn read_hidden(&mut self, prompt: &str) -> Result<Option<String>, Error> {
        if !self.interactive() {
            return Ok(None);
        }
        let mut out = std::io::stdout();
        write!(out, "{prompt}").map_err(io)?;
        out.flush().map_err(io)?;
        terminal::enable_raw_mode().map_err(io)?;
        let line = read_hidden_line();
        // The terminal is restored whatever happened.
        let restored = terminal::disable_raw_mode();
        writeln!(out).map_err(io)?;
        restored.map_err(io)?;
        line
    }

    fn read_key(&mut self) -> Result<Option<char>, Error> {
        if !self.interactive() {
            return Ok(None);
        }
        terminal::enable_raw_mode().map_err(io)?;
        let key = discard_keys().and_then(|()| read_key_press());
        let restored = terminal::disable_raw_mode();
        restored.map_err(io)?;
        key.map(Some)
    }

    fn confirm(&mut self, question: &str) -> Result<bool, Error> {
        if self.yes {
            println!("{question}");
            println!("{}", text::prompt::AUTO_ACCEPTED);
            return Ok(true);
        }
        print!("{question}{}", text::prompt::CONFIRM);
        std::io::stdout().flush().map_err(io)?;
        let mut input = String::new();
        std::io::stdin().read_line(&mut input).map_err(io)?;
        Ok(matches!(input.trim().to_lowercase().as_str(), "y" | "yes"))
    }
}

/// Discards what was typed before a prompt.
fn discard_keys() -> Result<(), Error> {
    while event::poll(std::time::Duration::ZERO).map_err(io)? {
        event::read().map_err(io)?;
    }
    Ok(())
}

/// Reads a key press from a terminal in raw mode.  A key that isn't a
/// character is a space.
#[allow(clippy::wildcard_enum_match_arm)]
fn read_key_press() -> Result<char, Error> {
    loop {
        let Event::Key(key) = event::read().map_err(io)? else {
            continue;
        };
        if key.kind != KeyEventKind::Press {
            continue;
        }
        return Ok(match key.code {
            KeyCode::Char('c') if key.modifiers.contains(KeyModifiers::CONTROL) => 'q',
            KeyCode::Char(c) => c.to_ascii_lowercase(),
            _ => ' ',
        });
    }
}

/// Reads a line from a terminal in raw mode.  `None` where the user pressed
/// Escape or Ctrl-C.
#[allow(clippy::wildcard_enum_match_arm)]
fn read_hidden_line() -> Result<Option<String>, Error> {
    let mut line = String::new();
    loop {
        let Event::Key(key) = event::read().map_err(io)? else {
            continue;
        };
        if key.kind != KeyEventKind::Press {
            continue;
        }
        match key.code {
            KeyCode::Enter => return Ok(Some(line)),
            KeyCode::Esc => return Ok(None),
            KeyCode::Char('c') if key.modifiers.contains(KeyModifiers::CONTROL) => {
                return Ok(None);
            }
            KeyCode::Backspace => {
                line.pop();
            }
            KeyCode::Char(c) => line.push(c),
            _ => {}
        }
    }
}
