//! Pluto's Rust side: one C interface around resvg. The header is src/image/pluto_formats.h, keep both in step.
//!
//! Every call checks its arguments, runs the parser on a thread with a stack of its own and turns a panic into an error code.
//! Nothing here opens files: fonts come from the caller, pictures only from inside the drawing.
use resvg::{tiny_skia, usvg};
use std::ffi::c_void;

pub const ABI: u32 = 1;
const OK: i32 = 0;
const BAD_ARGUMENT: i32 = 1;
const NOT_A_DRAWING: i32 = 2;
const FAILED: i32 = 3; // a panic or no memory
const MAX_SIDE: u32 = 16384;
const STACK: usize = 16 << 20;

/// Fonts, from the caller. `select`: the key of a face, 0 = none. `families` are UTF-8 names separated by line feeds, the generic
/// ones as in CSS ("sans-serif"). `ch` 0 = the face for this font, else a face that has this character. `load` lends the font file
/// for as long as the drawing lives.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct FontHost {
    ctx: *mut c_void,
    select: Option<unsafe extern "C" fn(*mut c_void, *const u8, usize, u32, u32, u32, u32) -> u64>,
    load: Option<unsafe extern "C" fn(*mut c_void, u64, *mut *const u8, *mut usize, *mut u32) -> i32>,
}
unsafe impl Send for FontHost {}
unsafe impl Sync for FontHost {}

struct Lent(*const u8, usize);
unsafe impl Send for Lent {}
unsafe impl Sync for Lent {}
impl AsRef<[u8]> for Lent {
    fn as_ref(&self) -> &[u8] {
        unsafe { std::slice::from_raw_parts(self.0, self.1) }
    }
}

impl FontHost {
    fn ask(&self, font: &usvg::Font, ch: u32) -> Option<usvg::FontKey> {
        let names: Vec<&str> = font
            .families()
            .iter()
            .map(|f| match f {
                usvg::FontFamily::Serif => "serif",
                usvg::FontFamily::SansSerif => "sans-serif",
                usvg::FontFamily::Cursive => "cursive",
                usvg::FontFamily::Fantasy => "fantasy",
                usvg::FontFamily::Monospace => "monospace",
                usvg::FontFamily::Named(s) => s.as_str(),
            })
            .collect();
        let names = names.join("\n");
        let style = match font.style() {
            usvg::FontStyle::Normal => 0,
            usvg::FontStyle::Oblique => 1,
            usvg::FontStyle::Italic => 2,
        };
        let stretch = font.stretch() as u32 + 1; // as DirectWrite counts: 1 ultra-condensed, 5 normal, 9 ultra-expanded
        let key = unsafe { self.select?(self.ctx, names.as_ptr(), names.len(), font.weight() as u32, style, stretch, ch) };
        (key != 0).then_some(usvg::FontKey(key))
    }
}
impl usvg::FontResolver for FontHost {
    fn select_font(&self, font: &usvg::Font) -> Option<usvg::FontKey> {
        self.ask(font, 0)
    }
    fn select_fallback(&self, c: char, font: &usvg::Font, used: &[usvg::FontKey]) -> Option<usvg::FontKey> {
        self.ask(font, c as u32).filter(|k| !used.contains(k))
    }
    fn load(&self, key: usvg::FontKey) -> Option<usvg::FontData> {
        let (mut p, mut n, mut index) = (std::ptr::null(), 0usize, 0u32);
        let ok = unsafe { self.load?(self.ctx, key.0, &mut p, &mut n, &mut index) };
        (ok != 0 && !p.is_null() && n > 0).then(|| usvg::FontData::new(Lent(p, n), index))
    }
}

pub struct Drawing(usvg::Tree);

/// Runs f on a thread with enough stack for deeply nested drawings. A panic there becomes None.
fn guarded<T: Send>(f: impl FnOnce() -> T + Send) -> Option<T> {
    std::thread::scope(|s| std::thread::Builder::new().stack_size(STACK).spawn_scoped(s, f).ok()?.join().ok())
}

#[unsafe(no_mangle)]
pub extern "C" fn pluto_formats_abi() -> u32 {
    ABI
}

/// data: UTF-8 text, only read during the call. size: width and height in CSS pixels.
/// # Safety
/// The pointers are valid for what they describe, fonts outlives the drawing.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn pluto_svg_open(data: *const u8, len: usize, fonts: *const FontHost, out: *mut *mut Drawing, size: *mut f32) -> i32 {
    if data.is_null() || len == 0 || len > 256 << 20 || fonts.is_null() || out.is_null() || size.is_null() {
        return BAD_ARGUMENT;
    }
    let (bytes, fonts) = unsafe { (std::slice::from_raw_parts(data, len), *fonts) };
    unsafe { *out = std::ptr::null_mut() };
    let tree = guarded(move || {
        let options = usvg::Options { max_depth: 512, font_family: "sans-serif".into(), ..Default::default() };
        let resolvers = usvg::Resolvers {
            image_href: usvg::ImageHrefResolver {
                resolve_data: usvg::ImageHrefResolver::default_data_resolver(),
                resolve_string: Box::new(|_, _, _| None), // never a file or an address
            },
            font: &fonts,
        };
        usvg::Tree::from_data(bytes, &options, &resolvers).ok()
    });
    match tree {
        None => FAILED,
        Some(None) => NOT_A_DRAWING,
        Some(Some(t)) => {
            let s = t.size();
            unsafe {
                *size = s.width();
                *size.add(1) = s.height();
                *out = Box::into_raw(Box::new(Drawing(t)));
            }
            OK
        }
    }
}

/// Draws over what is in pixels: w x h premultiplied BGRA, top row first, no padding, cap bytes. A drawing's point lands at
/// (x * scale + dx, y * scale + dy).
/// # Safety
/// drawing comes from pluto_svg_open, pixels has cap writable bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn pluto_svg_draw(drawing: *const Drawing, scale_x: f32, scale_y: f32, dx: f32, dy: f32, w: u32, h: u32, pixels: *mut u8, cap: usize) -> i32 {
    let need = w as usize * h as usize * 4;
    if drawing.is_null() || pixels.is_null() || w == 0 || h == 0 || w > MAX_SIDE || h > MAX_SIDE || cap < need {
        return BAD_ARGUMENT;
    }
    if ![scale_x, scale_y, dx, dy].iter().all(|v| v.is_finite()) || scale_x <= 0.0 || scale_y <= 0.0 {
        return BAD_ARGUMENT;
    }
    let (tree, buf) = unsafe { (&(*drawing).0, std::slice::from_raw_parts_mut(pixels, need)) };
    let swap = |b: &mut [u8]| b.chunks_exact_mut(4).for_each(|p| p.swap(0, 2));
    let done = guarded(move || {
        swap(buf);
        let Some(mut map) = tiny_skia::PixmapMut::from_bytes(buf, w, h) else { return false };
        resvg::render(tree, tiny_skia::Transform::from_row(scale_x, 0.0, 0.0, scale_y, dx, dy), &mut map);
        swap(map.data_mut());
        true
    });
    if done == Some(true) { OK } else { FAILED }
}

/// # Safety
/// drawing comes from pluto_svg_open and is not used again.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn pluto_svg_close(drawing: *mut Drawing) {
    if !drawing.is_null() {
        let d = unsafe { Box::from_raw(drawing) };
        let _ = guarded(move || drop(d)); // deep trees need the stack here as well
    }
}
