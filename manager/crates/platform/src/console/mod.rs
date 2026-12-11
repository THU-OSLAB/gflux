//! Guest console protocols; byte pumping and host terminal state belong to providers.
use std::io;
use std::path::Path;

use async_trait::async_trait;

use crate::process::ManagedProcess;

#[cfg(target_os = "linux")]
pub mod pty;
#[cfg(target_os = "linux")]
mod stdio;
#[cfg(target_os = "linux")]
mod terminal;
#[cfg(target_os = "linux")]
mod transport;

#[async_trait]
pub trait StdioSession: Send {
    fn qemu_args(&self) -> Vec<String>;
    async fn connect(&mut self, child: &mut dyn ManagedProcess) -> io::Result<()>;
    async fn pump(&mut self) -> io::Result<()>;
    fn signal(&mut self, signal: i32) -> io::Result<()>;
    fn outputs_done(&self) -> bool;
}

#[async_trait]
pub trait TerminalSession: Send {
    fn serial_chardev(&self) -> String;
    fn qemu_args(&self) -> Vec<String>;
    async fn connect(&mut self, child: &mut dyn ManagedProcess) -> io::Result<()>;
    async fn pump(&mut self) -> io::Result<()>;
    fn resize(&mut self) -> io::Result<()>;
    fn signal(&mut self, signal: i32) -> io::Result<()>;
    fn hung_up(&self) -> bool;
    fn output_pending(&self) -> io::Result<bool>;
}

pub trait ConsoleProvider: Sync {
    fn stdio(&self, runtime: &Path) -> io::Result<Box<dyn StdioSession>>;
    fn terminal(&self, runtime: &Path) -> io::Result<Box<dyn TerminalSession>>;
}

#[cfg(target_os = "linux")]
pub struct LinuxConsole;
#[cfg(target_os = "linux")]
impl ConsoleProvider for LinuxConsole {
    fn stdio(&self, runtime: &Path) -> io::Result<Box<dyn StdioSession>> {
        Ok(Box::new(stdio::Bridge::new(runtime)?))
    }
    fn terminal(&self, runtime: &Path) -> io::Result<Box<dyn TerminalSession>> {
        Ok(Box::new(terminal::Bridge::new(runtime)?))
    }
}

#[cfg(target_os = "linux")]
#[async_trait]
impl StdioSession for stdio::Bridge {
    fn qemu_args(&self) -> Vec<String> {
        self.qemu_args()
    }
    async fn connect(&mut self, child: &mut dyn ManagedProcess) -> io::Result<()> {
        self.connect(child).await
    }
    async fn pump(&mut self) -> io::Result<()> {
        self.pump().await
    }
    fn signal(&mut self, signal: i32) -> io::Result<()> {
        self.signal(signal)
    }
    fn outputs_done(&self) -> bool {
        self.outputs_done()
    }
}

#[cfg(target_os = "linux")]
#[async_trait]
impl TerminalSession for terminal::Bridge {
    fn serial_chardev(&self) -> String {
        format!(
            "socket,id=gflux-stdio,path={}",
            self.serial_path().display()
        )
    }
    fn qemu_args(&self) -> Vec<String> {
        self.qemu_args()
    }
    async fn connect(&mut self, child: &mut dyn ManagedProcess) -> io::Result<()> {
        self.connect(child).await
    }
    async fn pump(&mut self) -> io::Result<()> {
        self.pump().await
    }
    fn resize(&mut self) -> io::Result<()> {
        self.resize()
    }
    fn signal(&mut self, signal: i32) -> io::Result<()> {
        self.signal(signal)
    }
    fn hung_up(&self) -> bool {
        self.hung_up()
    }
    fn output_pending(&self) -> io::Result<bool> {
        self.output_pending()
    }
}
