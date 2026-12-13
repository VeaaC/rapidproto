//! The error type returned by generated `decode` entry points.

use crate::arena::ArenaExhausted;

/// Why a decode failed.
#[non_exhaustive]
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum ErrorKind {
    /// The input ended in the middle of a field.
    Truncated,
    /// A field tag has field number 0, a field number above 2^29 - 1, or one of the reserved wire
    /// types 6 and 7.
    InvalidTag,
    /// A varint is longer than ten bytes or does not fit in 64 bits.
    VarintOverflow,
    /// An end-group tag has no matching start-group tag.
    ///
    /// The offset is where the value of the group around the tag starts, or of the outermost one
    /// when groups nest directly inside each other. For a tag outside any group, it is the byte after
    /// the tag.
    InvalidWireType,
    /// Sub-messages or groups nest too deep.
    ///
    /// An arena decoder allows [`MAX_DECODE_DEPTH`](crate::MAX_DECODE_DEPTH) levels. Every decoder
    /// limits groups to that depth, whether it reads or skips them.
    DepthLimitExceeded,
    /// The arena could not allocate.
    ///
    /// Its buffer is full and it cannot grow, it reached the limit from
    /// [`Arena::set_capacity_limit`](crate::Arena::set_capacity_limit), or the global allocator failed.
    ArenaExhausted,
    /// An arena decoder found no value for a `required` field.
    ///
    /// [`DecodeError::field_number`] gives the field's number.
    MissingRequired,
    /// A singular message or group field appears more than once.
    ///
    /// An arena decoder returns this where Protobuf would merge the two. A singular field of another
    /// type keeps its last value. [`DecodeError::field_number`] gives the field's number. A message
    /// or group member of a oneof fails only when it arrives again before another member of the same
    /// oneof. A message value that appears twice in one map entry fails too, with the map field's
    /// number.
    RepeatedSingularMessage,
    /// The input is longer than `u32::MAX` bytes.
    InputTooLarge,
    /// A `string` is not valid UTF-8.
    ///
    /// A decoder never returns this, since it does not check strings. It comes from `From<Utf8Error>`,
    /// so `?` on [`ProtoStr::to_str`](crate::ProtoStr::to_str) works in a stream handler. The offset is
    /// the position of the first invalid byte in the string, not in the input.
    InvalidUtf8,
}

/// The error a decoder returns.
///
/// It holds an [`ErrorKind`], a byte offset and, for some kinds, a field number.
///
/// The offset counts from the start of the message that failed. For a sub-message or a map entry, that
/// is the first byte after its length prefix, and for a group the first byte after its start-group tag.
/// A value that is cut short, or a malformed group, reports where its value starts, just after its
/// tag. An [`ArenaExhausted`](ErrorKind::ArenaExhausted),
/// [`MissingRequired`](ErrorKind::MissingRequired) or [`InputTooLarge`](ErrorKind::InputTooLarge)
/// error has no position in the input. A decoder reports it at offset 0, and its text leaves the
/// offset out.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct DecodeError {
    kind: ErrorKind,
    offset: usize,
    field: Option<u32>,
}

impl DecodeError {
    /// Creates an error of `kind` at `offset`, with no field number.
    ///
    /// A stream handler can return one to end the decode.
    #[inline]
    pub fn new(kind: ErrorKind, offset: usize) -> Self {
        Self {
            kind,
            offset,
            field: None,
        }
    }

    /// Attaches the field number this error concerns, such as a missing `required` field's.
    #[doc(hidden)]
    #[inline]
    #[must_use]
    pub fn with_field(mut self, field: u32) -> Self {
        self.field = Some(field);
        self
    }

    /// Returns the kind of failure.
    #[inline]
    pub fn kind(&self) -> ErrorKind {
        self.kind
    }

    /// Returns the byte offset of the failure, counted from the start of the message that failed.
    #[inline]
    pub fn offset(&self) -> usize {
        self.offset
    }

    /// Returns the number of the field the error is about, such as a missing `required` field.
    #[inline]
    pub fn field_number(&self) -> Option<u32> {
        self.field
    }
}

impl core::fmt::Display for DecodeError {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        let offset = self.offset;
        // A field number comes only from a decoder, and only with `MissingRequired` or
        // `RepeatedSingularMessage`. A handler's error, built with `new`, has none.
        match (self.kind, self.field) {
            (ErrorKind::Truncated, _) => write!(f, "truncated input at offset {offset}"),
            (ErrorKind::InvalidTag, _) => write!(f, "invalid field tag at offset {offset}"),
            (ErrorKind::VarintOverflow, _) => write!(f, "varint overflow at offset {offset}"),
            (ErrorKind::InvalidWireType, _) => {
                write!(f, "unmatched end-group tag at offset {offset}")
            }
            (ErrorKind::DepthLimitExceeded, _) => {
                write!(f, "depth limit exceeded at offset {offset}")
            }
            (ErrorKind::ArenaExhausted, _) => f.write_str("arena exhausted"),
            (ErrorKind::MissingRequired, Some(field)) => {
                write!(f, "missing required field {field}")
            }
            (ErrorKind::MissingRequired, None) => f.write_str("missing required field"),
            (ErrorKind::RepeatedSingularMessage, Some(field)) => {
                write!(
                    f,
                    "sub-message in field {field} occurs twice at offset {offset}"
                )
            }
            (ErrorKind::RepeatedSingularMessage, None) => {
                write!(f, "sub-message occurs twice at offset {offset}")
            }
            (ErrorKind::InputTooLarge, _) => f.write_str("input of 4 GiB or more"),
            (ErrorKind::InvalidUtf8, _) => {
                write!(f, "invalid UTF-8 at byte {offset} of a string")
            }
        }
    }
}

// `core::error::Error` works in `no_std` too, so no feature gate is needed.
impl core::error::Error for DecodeError {}

impl From<ArenaExhausted> for DecodeError {
    /// An [`ArenaExhausted`](ErrorKind::ArenaExhausted) error at offset 0, since the arena does not
    /// know a position in the input.
    #[inline]
    fn from(_: ArenaExhausted) -> Self {
        DecodeError::new(ErrorKind::ArenaExhausted, 0)
    }
}

impl From<core::str::Utf8Error> for DecodeError {
    /// An [`InvalidUtf8`](ErrorKind::InvalidUtf8) error at the first invalid byte of the string.
    #[inline]
    fn from(error: core::str::Utf8Error) -> Self {
        DecodeError::new(ErrorKind::InvalidUtf8, error.valid_up_to())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn invalid_utf8_reports_its_position_in_the_string() {
        let to_str = |bytes: &[u8]| -> Result<(), DecodeError> {
            core::str::from_utf8(bytes)?;
            Ok(())
        };
        let error = to_str(b"ab\xffc").unwrap_err();
        assert_eq!((error.kind(), error.offset()), (ErrorKind::InvalidUtf8, 2));
        assert_eq!(error.to_string(), "invalid UTF-8 at byte 2 of a string");
    }

    #[test]
    fn display_gives_an_offset_only_where_the_input_has_a_position() {
        use ErrorKind::*;
        let at = |kind| DecodeError::new(kind, 7);
        let cases = [
            (at(Truncated), "truncated input at offset 7"),
            (at(InvalidTag), "invalid field tag at offset 7"),
            (at(VarintOverflow), "varint overflow at offset 7"),
            (at(InvalidWireType), "unmatched end-group tag at offset 7"),
            (at(DepthLimitExceeded), "depth limit exceeded at offset 7"),
            (at(ArenaExhausted), "arena exhausted"),
            (
                at(MissingRequired).with_field(3),
                "missing required field 3",
            ),
            (at(MissingRequired), "missing required field"),
            (
                at(RepeatedSingularMessage).with_field(4),
                "sub-message in field 4 occurs twice at offset 7",
            ),
            (
                at(RepeatedSingularMessage),
                "sub-message occurs twice at offset 7",
            ),
            (at(InputTooLarge), "input of 4 GiB or more"),
        ];
        for (error, text) in cases {
            assert_eq!(error.to_string(), text);
        }
    }
}
