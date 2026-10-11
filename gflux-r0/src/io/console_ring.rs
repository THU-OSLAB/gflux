//! Bounded console buffering. Failed admission leaves the queue unchanged;
//! callers apply backpressure rather than dropping diagnostics.
pub struct ConsoleRing<const N: usize> {
    bytes: [u8; N],
    head: usize,
    len: usize,
}

impl<const N: usize> ConsoleRing<N> {
    pub const fn new() -> Self {
        Self {
            bytes: [0; N],
            head: 0,
            len: 0,
        }
    }

    pub fn push(&mut self, input: &[u8], text: bool) -> bool {
        let needed = input.len()
            + if text {
                input.iter().filter(|&&b| b == b'\n').count()
            } else {
                0
            };
        if needed > N - self.len {
            return false;
        }
        for &byte in input {
            if text && byte == b'\n' {
                self.byte(b'\r');
            }
            self.byte(byte);
        }
        true
    }

    fn byte(&mut self, byte: u8) {
        self.bytes[(self.head + self.len) % N] = byte;
        self.len += 1;
    }

    /// Stop at a line boundary so independent instances do not mix lines.
    pub fn pop(&mut self, output: &mut [u8]) -> (usize, bool) {
        let mut count = 0;
        let mut newline = false;
        while count < output.len() && self.len != 0 {
            let byte = self.bytes[self.head];
            self.head = (self.head + 1) % N;
            self.len -= 1;
            output[count] = byte;
            count += 1;
            if byte == b'\n' {
                newline = true;
                break;
            }
        }
        (count, newline || self.len == 0)
    }
}

impl<const N: usize> Default for ConsoleRing<N> {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn backpressure_and_wrap_preserve_text_and_raw_bytes() {
        let mut ring = ConsoleRing::<8>::new();
        assert!(ring.push(b"ab\n", true));
        assert!(!ring.push(b"xyz\n", true));
        let mut out = [0; 8];
        assert_eq!(ring.pop(&mut out), (4, true));
        assert_eq!(&out[..4], b"ab\r\n");
        assert!(ring.push(b"xyz\n", false));
        assert!(ring.push(b"pq", false));
        assert_eq!(ring.pop(&mut out), (4, true));
        assert_eq!(&out[..4], b"xyz\n");
        assert_eq!(ring.pop(&mut out), (2, true));
        assert_eq!(&out[..2], b"pq");
    }

    #[test]
    fn long_lines_keep_the_output_owner_until_a_boundary() {
        let mut ring = ConsoleRing::<16>::new();
        assert!(ring.push(b"abcdef\nq\n", false));
        let mut out = [0; 4];
        assert_eq!(ring.pop(&mut out), (4, false));
        assert_eq!(&out, b"abcd");
        assert_eq!(ring.pop(&mut out), (3, true));
        assert_eq!(&out[..3], b"ef\n");
    }
}
