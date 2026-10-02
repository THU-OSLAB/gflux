//! MC146818 calendar decoding, independent of privileged I/O.
//!
//! The Q35 RTC has a century register at 0x32. An absent century uses the
//! conventional 1970..2069 window; malformed calendar data is never published.

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct Calendar {
    pub second: u8,
    pub minute: u8,
    pub hour: u8,
    pub day: u8,
    pub month: u8,
    pub year: u8,
    pub century: u8,
    pub control: u8,
}

fn decode(raw: u8, binary: bool) -> Option<u32> {
    if binary {
        Some(u32::from(raw))
    } else if raw & 15 <= 9 && raw >> 4 <= 9 {
        Some(u32::from(raw >> 4) * 10 + u32::from(raw & 15))
    } else {
        None
    }
}

fn leap(year: u32) -> bool {
    year.is_multiple_of(4) && (!year.is_multiple_of(100) || year.is_multiple_of(400))
}

impl Calendar {
    pub fn unix_seconds(self) -> Option<u64> {
        // SET stops updates. A frozen or invalid sample is not a clock source.
        if self.control & 0x80 != 0 {
            return None;
        }
        let binary = self.control & 4 != 0;
        let second = decode(self.second, binary)?;
        let minute = decode(self.minute, binary)?;
        let mut hour = decode(self.hour & 0x7f, binary)?;
        if self.control & 2 == 0 {
            if !(1..=12).contains(&hour) {
                return None;
            }
            hour = hour % 12 + if self.hour & 0x80 != 0 { 12 } else { 0 };
        } else if self.hour & 0x80 != 0 {
            return None;
        }
        let day = decode(self.day, binary)?;
        let month = decode(self.month, binary)?;
        let low_year = decode(self.year, binary)?;
        if second > 59 || minute > 59 || hour > 23 || low_year > 99 || !(1..=12).contains(&month) {
            return None;
        }
        let century = match self.century {
            0 | 0xff => {
                if low_year >= 70 {
                    19
                } else {
                    20
                }
            }
            raw => decode(raw, binary)?,
        };
        let year = century * 100 + low_year;
        if !(1970..=2399).contains(&year) {
            return None;
        }
        const MONTH_START: [u16; 12] = [0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334];
        const MONTH_LENGTH: [u8; 12] = [31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31];
        let index = month as usize - 1;
        let leap_day = u32::from(leap(year) && month == 2);
        if day == 0 || day > u32::from(MONTH_LENGTH[index]) + leap_day {
            return None;
        }
        let previous = year - 1;
        let leap_years =
            previous / 4 - previous / 100 + previous / 400 - (1969 / 4 - 1969 / 100 + 1969 / 400);
        let days = u64::from(
            (year - 1970) * 365
                + leap_years
                + u32::from(MONTH_START[index])
                + u32::from(leap(year) && month > 2)
                + day
                - 1,
        );
        Some(((days * 24 + u64::from(hour)) * 60 + u64::from(minute)) * 60 + u64::from(second))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn calendar() -> Calendar {
        Calendar {
            second: 0,
            minute: 0,
            hour: 0,
            day: 1,
            month: 1,
            year: 0,
            century: 0x20,
            control: 2,
        }
    }

    #[test]
    fn epoch_and_century_boundaries() {
        assert_eq!(
            Calendar {
                year: 0x70,
                century: 0x19,
                ..calendar()
            }
            .unix_seconds(),
            Some(0)
        );
        assert_eq!(calendar().unix_seconds(), Some(946684800));
        assert_eq!(
            Calendar {
                century: 0,
                year: 0x70,
                ..calendar()
            }
            .unix_seconds(),
            Some(0)
        );
        assert_eq!(
            Calendar {
                century: 0xff,
                ..calendar()
            }
            .unix_seconds(),
            Some(946684800)
        );
        assert_eq!(
            Calendar {
                year: 0x69,
                century: 0x19,
                ..calendar()
            }
            .unix_seconds(),
            None
        );
    }

    #[test]
    fn bcd_binary_and_twelve_hour() {
        let bcd = Calendar {
            hour: 0x23,
            minute: 0x59,
            second: 0x58,
            ..calendar()
        };
        let binary = Calendar {
            hour: 23,
            minute: 59,
            second: 58,
            century: 20,
            control: 6,
            ..calendar()
        };
        assert_eq!(bcd.unix_seconds(), Some(946771198));
        assert_eq!(bcd.unix_seconds(), binary.unix_seconds());
        assert_eq!(
            Calendar {
                control: 0,
                hour: 0x12,
                ..calendar()
            }
            .unix_seconds(),
            calendar().unix_seconds()
        );
        assert_eq!(
            Calendar {
                control: 0,
                hour: 0x92,
                ..calendar()
            }
            .unix_seconds(),
            Some(946728000)
        );
        assert_eq!(
            Calendar {
                control: 4,
                century: 20,
                hour: 0x81,
                ..calendar()
            }
            .unix_seconds(),
            Some(946731600)
        );
    }

    #[test]
    fn validates_leap_days_and_registers() {
        let february = Calendar {
            month: 2,
            day: 0x29,
            ..calendar()
        };
        assert_eq!(february.unix_seconds(), Some(951782400));
        assert_eq!(
            Calendar {
                century: 0x21,
                ..february
            }
            .unix_seconds(),
            None
        );
        assert_eq!(
            Calendar {
                year: 1,
                ..february
            }
            .unix_seconds(),
            None
        );
        for invalid in [
            Calendar {
                month: 0,
                ..calendar()
            },
            Calendar {
                day: 0,
                ..calendar()
            },
            Calendar {
                second: 0x60,
                ..calendar()
            },
            Calendar {
                minute: 0x1a,
                ..calendar()
            },
            Calendar {
                hour: 0x80,
                ..calendar()
            },
            Calendar {
                control: 0x82,
                ..calendar()
            },
            Calendar {
                control: 0,
                hour: 0,
                ..calendar()
            },
            Calendar {
                century: 0x24,
                ..calendar()
            },
        ] {
            assert_eq!(invalid.unix_seconds(), None, "{invalid:?}");
        }
    }
}
