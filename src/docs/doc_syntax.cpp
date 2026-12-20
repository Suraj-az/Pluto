// Tiny single-pass syntax highlighters (no regex engine). One generic tokenizer driven by a
// per-language table covers the C family, scripting languages, SQL, shells...; small dedicated
// tokenizers handle JSON, XML/HTML, INI/TOML, YAML, CSS, diff and logs.
#include "doc_common.h"
#include <unordered_set>

namespace glimpse {
namespace docs {

enum class Fam : uint8_t { Plain, Generic, Json, Xml, Ini, Yaml, Css, Diff, Log, Markdown };

enum : uint32_t {
    F_PREPROC = 1u << 0,   // '#' at line start = preprocessor line
    F_BACKTICK = 1u << 1,  // `strings` (may span lines)
    F_TRIPLE = 1u << 2,    // """ / ''' strings (may span lines)
    F_CHARLIT = 1u << 3,   // '' is a short char literal (Rust lifetimes etc. stay plain)
    F_CI = 1u << 4,        // case-insensitive keywords
    F_DOLLAR = 1u << 5,    // $variables
    F_AT = 1u << 6,        // @decorators / annotations
    F_CAPTYPE = 1u << 7,   // Capitalized identifiers are types
    F_FUNC = 1u << 8,      // identifier followed by '(' is a function
    F_NOESC = 1u << 9,     // backslash is not an escape in strings
    F_BATCH = 1u << 10,    // rem / :: / :labels
    F_TEXCMD = 1u << 11,   // \commands
    F_PCTVAR = 1u << 12,   // %variables%
    F_DASHKW = 1u << 13,   // -operators (PowerShell)
    F_LISP = 1u << 14,     // identifiers may contain - ? ! * + < > = /
    F_PROSE = 1u << 15,    // proportional font + word wrap
    F_NOSQ = 1u << 16,     // ' does not start a string
    F_COLONKEY = 1u << 17, // INI family: "key: value" allowed (properties)
};

struct LangInfo {
    const wchar_t* name;
    Fam fam;
    const wchar_t* exts;      // space separated
    const wchar_t* fences;    // extra markdown fence names
    const wchar_t* kw;
    const wchar_t* types;
    const wchar_t* line1;
    const wchar_t* line2;
    const wchar_t* bopen;
    const wchar_t* bclose;
    uint32_t flags;
};

namespace {

#define C_KW L"auto break case char const continue default do double else enum extern float for goto if inline int long register restrict return short signed sizeof static struct switch typedef union unsigned void volatile while _Bool bool true false NULL "
#define CPP_KW C_KW L"alignas alignof and asm catch class concept consteval constexpr constinit const_cast co_await co_return co_yield decltype delete dynamic_cast explicit export friend mutable namespace new noexcept not nullptr operator or override final private protected public reinterpret_cast requires static_assert static_cast template this thread_local throw try typeid typename using virtual wchar_t char8_t char16_t char32_t "
#define JS_KW L"break case catch class const continue debugger default delete do else export extends finally for function if import in instanceof let new return super switch this throw try typeof var void while with yield async await of static get set true false null undefined NaN Infinity "

const LangInfo kLangs[] = {
    {L"Plain text", Fam::Plain, L"txt text rst adoc asciidoc me 1st", L"text txt plain", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, F_PROSE},
    {L"Text", Fam::Plain, L"nfo diz sln lock csv tsv tab psv", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0},
    {L"Log", Fam::Log, L"log srt vtt out err", L"log", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0},
    {L"C", Fam::Generic, L"c", L"c", C_KW, L"size_t ssize_t ptrdiff_t uint8_t uint16_t uint32_t uint64_t int8_t int16_t int32_t int64_t uintptr_t FILE",
     L"//", nullptr, L"/*", L"*/", F_PREPROC | F_CHARLIT | F_FUNC},
    {L"C++", Fam::Generic, L"cpp cc cxx c++ hpp hh hxx h h++ inl ipp tpp ino cu cuh", L"cpp c++ cxx cc hpp cuda",
     CPP_KW, L"std string wstring string_view wstring_view vector map unordered_map set unordered_set unique_ptr shared_ptr weak_ptr optional variant function array deque list pair tuple size_t ptrdiff_t uint8_t uint16_t uint32_t uint64_t int8_t int16_t int32_t int64_t uintptr_t HRESULT HWND HANDLE DWORD UINT BOOL WPARAM LPARAM LRESULT ComPtr",
     L"//", nullptr, L"/*", L"*/", F_PREPROC | F_CHARLIT | F_FUNC},
    {L"C#", Fam::Generic, L"cs csx cake", L"cs csharp c#",
     L"abstract as base bool break byte case catch char checked class const continue decimal default delegate do double else enum event explicit extern false finally fixed float for foreach goto if implicit in int interface internal is lock long namespace new null object operator out override params private protected public readonly ref return sbyte sealed short sizeof stackalloc static string struct switch this throw true try typeof uint ulong unchecked unsafe ushort using virtual void volatile while var async await dynamic get set value yield record init required nameof when where with global partial",
     nullptr, L"//", nullptr, L"/*", L"*/", F_PREPROC | F_CHARLIT | F_FUNC | F_CAPTYPE},
    {L"Java", Fam::Generic, L"java jav", L"java",
     L"abstract assert boolean break byte case catch char class const continue default do double else enum extends final finally float for goto if implements import instanceof int interface long native new package private protected public return short static strictfp super switch synchronized this throw throws transient try void volatile while true false null var record sealed permits yield",
     nullptr, L"//", nullptr, L"/*", L"*/", F_CHARLIT | F_FUNC | F_CAPTYPE | F_AT},
    {L"JavaScript", Fam::Generic, L"js mjs cjs jsx es6", L"js javascript jsx node", JS_KW, nullptr, L"//", nullptr, L"/*", L"*/",
     F_BACKTICK | F_FUNC | F_CAPTYPE},
    {L"TypeScript", Fam::Generic, L"ts tsx mts cts", L"ts typescript tsx",
     JS_KW L"abstract as any boolean constructor declare enum from implements interface keyof module namespace never number object private protected public readonly require string symbol type unique unknown is infer satisfies override",
     nullptr, L"//", nullptr, L"/*", L"*/", F_BACKTICK | F_FUNC | F_CAPTYPE | F_AT},
    {L"Go", Fam::Generic, L"go", L"go golang",
     L"break case chan const continue default defer else fallthrough for func go goto if import interface map package range return select struct switch type var true false nil iota",
     L"bool byte complex64 complex128 error float32 float64 int int8 int16 int32 int64 rune string uint uint8 uint16 uint32 uint64 uintptr any make new len cap append panic recover",
     L"//", nullptr, L"/*", L"*/", F_BACKTICK | F_CHARLIT | F_FUNC},
    {L"Rust", Fam::Generic, L"rs", L"rust rs",
     L"as async await break const continue crate dyn else enum extern false fn for if impl in let loop match mod move mut pub ref return self Self static struct super trait true type unsafe use where while",
     L"i8 i16 i32 i64 i128 isize u8 u16 u32 u64 u128 usize f32 f64 bool char str String Vec Option Some None Result Ok Err Box",
     L"//", nullptr, L"/*", L"*/", F_CHARLIT | F_FUNC | F_CAPTYPE},
    {L"Swift", Fam::Generic, L"swift", L"swift",
     L"associatedtype class deinit enum extension fileprivate func import init inout internal let open operator private protocol public rethrows static struct subscript typealias var break case continue default defer do else fallthrough for guard if in repeat return switch where while as catch false is nil super self Self throw throws true try async await some any",
     nullptr, L"//", nullptr, L"/*", L"*/", F_FUNC | F_CAPTYPE | F_AT},
    {L"Kotlin", Fam::Generic, L"kt kts", L"kotlin kt",
     L"as break class continue do else false for fun if in interface is null object package return super this throw true try typealias typeof val var when while by catch constructor finally get import init set where actual abstract annotation companion const crossinline data enum expect external final infix inline inner internal lateinit noinline open operator out override private protected public reified sealed suspend tailrec vararg",
     nullptr, L"//", nullptr, L"/*", L"*/", F_CHARLIT | F_FUNC | F_CAPTYPE | F_AT},
    {L"PHP", Fam::Generic, L"php phtml php3 php4 php5 phps", L"php",
     L"abstract and array as break callable case catch class clone const continue declare default do echo else elseif empty enddeclare endfor endforeach endif endswitch endwhile extends final finally fn for foreach function global goto if implements include include_once instanceof insteadof interface isset list match namespace new or print private protected public readonly require require_once return static switch throw trait try unset use var while xor yield true false null self parent",
     nullptr, L"//", L"#", L"/*", L"*/", F_DOLLAR | F_FUNC | F_CAPTYPE},
    {L"Dart", Fam::Generic, L"dart", L"dart",
     L"abstract as assert async await break case catch class const continue covariant default deferred do dynamic else enum export extends extension external factory false final finally for Function get hide if implements import in interface is late library mixin new null on operator part required rethrow return sealed set show static super switch sync this throw true try typedef var void when while with yield",
     L"int double num String bool List Map Set", L"//", nullptr, L"/*", L"*/", F_FUNC | F_CAPTYPE | F_AT},
    {L"Scala", Fam::Generic, L"scala sc sbt", L"scala",
     L"abstract case catch class def do else extends false final finally for forSome if implicit import lazy match new null object override package private protected return sealed super this throw trait try true type val var while with yield given using enum then export",
     nullptr, L"//", nullptr, L"/*", L"*/", F_CHARLIT | F_FUNC | F_CAPTYPE | F_AT},
    {L"Groovy", Fam::Generic, L"groovy gradle gvy", L"groovy gradle",
     L"abstract as assert boolean break byte case catch char class const continue def default do double else enum extends false final finally float for goto if implements import in instanceof int interface long native new null package private protected public return short static super switch synchronized this throw throws trait transient true try var void volatile while",
     nullptr, L"//", nullptr, L"/*", L"*/", F_FUNC | F_CAPTYPE | F_AT},
    {L"Shader", Fam::Generic, L"hlsl hlsli glsl vert frag geom tesc tese comp fx fxh shader cg compute usf ush wgsl metal", L"hlsl glsl shader wgsl metal",
     L"attribute const uniform varying buffer shared layout centroid flat smooth noperspective patch sample break continue do for while switch case default if else subroutine in out inout void true false invariant precise discard return struct precision highp mediump lowp cbuffer tbuffer register packoffset groupshared static numthreads technique pass fn let var",
     L"float double int bool uint mat2 mat3 mat4 vec2 vec3 vec4 ivec2 ivec3 ivec4 bvec2 bvec3 bvec4 uvec2 uvec3 uvec4 dvec2 dvec3 dvec4 sampler1D sampler2D sampler3D samplerCube sampler2DShadow float2 float3 float4 float2x2 float3x3 float4x4 half half2 half3 half4 int2 int3 int4 uint2 uint3 uint4 Texture2D Texture3D TextureCube SamplerState SamplerComparisonState RWTexture2D StructuredBuffer RWStructuredBuffer ByteAddressBuffer f32 i32 u32 vec2f vec3f vec4f",
     L"//", nullptr, L"/*", L"*/", F_PREPROC | F_FUNC},
    {L"Objective-C", Fam::Generic, L"m mm", L"objc objective-c objectivec",
     CPP_KW L"self super nil YES NO id instancetype nonatomic strong weak assign copy readonly readwrite BOOL", nullptr,
     L"//", nullptr, L"/*", L"*/", F_PREPROC | F_CHARLIT | F_FUNC | F_AT | F_CAPTYPE},
    {L"Python", Fam::Generic, L"py pyw pyi pyx pxd gyp gypi bzl", L"py python python3 py3",
     L"False None True and as assert async await break class continue def del elif else except finally for from global if import in is lambda nonlocal not or pass raise return try while with yield match case self cls",
     L"print len range int str float list dict set tuple bool object type super isinstance bytes open enumerate zip map filter sorted",
     L"#", nullptr, nullptr, nullptr, F_TRIPLE | F_AT | F_FUNC | F_CAPTYPE},
    {L"Ruby", Fam::Generic, L"rb rake gemspec ru erb", L"ruby rb",
     L"BEGIN END alias and begin break case class def do else elsif end ensure false for if in module next nil not or redo rescue retry return self super then true undef unless until when while yield require require_relative attr_accessor attr_reader attr_writer puts private protected public lambda proc",
     nullptr, L"#", nullptr, L"=begin", L"=end", F_FUNC | F_CAPTYPE},
    {L"Perl", Fam::Generic, L"pl pm t pod", L"perl pl",
     L"my our local sub if elsif else unless while until for foreach do last next redo return use require package no print printf say die warn eval defined undef shift push pop qw qq bless ref scalar keys values each exists delete wantarray",
     nullptr, L"#", nullptr, nullptr, nullptr, F_DOLLAR | F_FUNC},
    {L"Lua", Fam::Generic, L"lua luau", L"lua",
     L"and break do else elseif end false for function goto if in local nil not or repeat return then true until while self require",
     nullptr, L"--", nullptr, L"--[[", L"]]", F_FUNC},
    {L"R", Fam::Generic, L"r rmd", L"r",
     L"if else repeat while function for in next break TRUE FALSE NULL Inf NaN NA library require return", nullptr,
     L"#", nullptr, nullptr, nullptr, F_FUNC},
    {L"Shell", Fam::Generic, L"sh bash zsh fish ksh csh tcsh bashrc zshrc profile bash_profile bash_logout zprofile envrc awk sed", L"sh bash shell zsh fish console shellscript awk sed",
     L"if then else elif fi case esac for select while until do done in function time coproc return exit break continue local export readonly declare typeset unset shift source alias echo printf read cd pwd test set trap eval exec true false BEGIN END print getline next",
     nullptr, L"#", nullptr, nullptr, nullptr, F_DOLLAR},
    {L"PowerShell", Fam::Generic, L"ps1 psm1 psd1 ps1xml pssc", L"powershell ps1 ps pwsh",
     L"begin break catch class continue data define do dynamicparam else elseif end enum exit filter finally for foreach from function hidden if in param process return static switch throw trap try until using var while workflow -eq -ne -gt -ge -lt -le -like -notlike -match -notmatch -replace -contains -notcontains -in -notin -and -or -not -xor -band -bor -is -isnot -as -f -split -join -ceq -cne -ilike -imatch",
     nullptr, L"#", nullptr, L"<#", L"#>", F_CI | F_DOLLAR | F_DASHKW | F_NOESC | F_FUNC},
    {L"Batch", Fam::Generic, L"bat cmd btm", L"bat batch cmd",
     L"if else for in do goto call exit set setlocal endlocal echo off on not exist defined errorlevel equ neq lss leq gtr geq shift pushd popd cd chdir start choice pause title cls copy xcopy robocopy move del erase ren rename mkdir md rmdir rd type nul enabledelayedexpansion",
     nullptr, nullptr, nullptr, nullptr, nullptr, F_CI | F_BATCH | F_PCTVAR | F_NOESC | F_NOSQ},
    {L"SQL", Fam::Generic, L"sql ddl dml pgsql mysql psql hql", L"sql mysql postgres postgresql pgsql tsql sqlite plsql",
     L"select from where and or not insert into values update set delete create table view index drop alter add column primary key foreign references unique null is in like between join inner left right outer full cross on as group by order having limit offset union all distinct case when then else end exists default constraint check begin commit rollback transaction declare if while return returns function procedure trigger database schema use go with recursive asc desc top int integer bigint smallint tinyint varchar nvarchar char nchar text date datetime datetime2 timestamp time boolean bit decimal numeric float real double blob clob serial autoincrement auto_increment true false count sum avg min max coalesce cast convert over partition row_number exec execute grant revoke truncate merge using replace",
     nullptr, L"--", L"#", L"/*", L"*/", F_CI | F_NOESC},
    {L"JSON", Fam::Json, L"json jsonc json5 jsonl ndjson geojson webmanifest har babelrc eslintrc prettierrc ipynb code-workspace", L"json jsonc json5 jsonl",
     nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0},
    {L"XML", Fam::Xml, L"xml xaml csproj vcxproj vbproj fsproj proj props targets nuspec plist manifest config resx xsd xsl xslt wsdl rss atom kml gpx dae fcpxml xmp storyboard xib wxs wxi filters user ruleset natvis appxmanifest", L"xml xaml plist",
     nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0},
    {L"HTML", Fam::Xml, L"html htm xhtml shtml vue svelte astro cshtml razor jsp asp aspx hbs handlebars mustache twig", L"html htm xhtml vue svelte",
     nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0},
    {L"INI", Fam::Ini, L"ini cfg conf cnf env properties reg inf editorconfig gitattributes gitconfig gitmodules npmrc yarnrc url desktop service prefs ass ssa", L"ini cfg conf properties env dotenv",
     nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, F_COLONKEY},
    {L"TOML", Fam::Ini, L"toml", L"toml", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0},
    {L"YAML", Fam::Yaml, L"yaml yml clang-format clang-tidy", L"yaml yml", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0},
    {L"CSS", Fam::Css, L"css", L"css", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0},
    {L"SCSS", Fam::Css, L"scss sass less styl", L"scss sass less", nullptr, nullptr, L"//", nullptr, nullptr, nullptr, 0},
    {L"Diff", Fam::Diff, L"diff patch rej", L"diff patch", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0},
    {L"Markdown", Fam::Markdown, L"md markdown mdown mkd mkdn mdx", L"md markdown", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, F_PROSE},
    {L"Makefile", Fam::Generic, L"mk mak make", L"make makefile mk",
     L"ifeq ifneq ifdef ifndef else endif include define endef export unexport override vpath .PHONY", nullptr,
     L"#", nullptr, nullptr, nullptr, F_DOLLAR | F_NOESC},
    {L"Dockerfile", Fam::Generic, L"dockerfile containerfile", L"dockerfile docker",
     L"from run cmd label maintainer expose env add copy entrypoint volume user workdir arg onbuild stopsignal healthcheck shell as", nullptr,
     L"#", nullptr, nullptr, nullptr, F_CI | F_DOLLAR},
    {L"CMake", Fam::Generic, L"cmake", L"cmake",
     L"if elseif else endif foreach endforeach while endwhile function endfunction macro endmacro set unset option project cmake_minimum_required add_executable add_library target_link_libraries target_include_directories target_compile_definitions target_compile_options target_sources include_directories find_package install message add_subdirectory add_definitions include return list string file get_filename_component configure_file add_custom_command add_custom_target set_target_properties public private interface required",
     nullptr, L"#", nullptr, nullptr, nullptr, F_CI | F_DOLLAR},
    {L"Visual Basic", Fam::Generic, L"vb vbs bas vba cls frm", L"vb vbnet vbscript vbs vba",
     L"addhandler addressof alias and andalso as boolean byref byte byval call case catch cbool cbyte cchar cdate cdbl cdec char cint class clng cobj const continue csbyte cshort csng cstr ctype cuint culng cushort date decimal declare default delegate dim directcast do double each else elseif end endif enum erase error event exit false finally for friend function get gettype global gosub goto handles if implements imports in inherits integer interface is isnot let lib like long loop me mod module mustinherit mustoverride mybase myclass namespace narrowing new next not nothing notinheritable notoverridable object of on operator option optional or orelse overloads overridable overrides paramarray partial private property protected public raiseevent readonly redim removehandler resume return sbyte select set shadows shared short single static step stop string structure sub synclock then throw to true try trycast typeof uinteger ulong ushort using variant wend when while widening with withevents writeonly xor",
     nullptr, L"'", L"rem ", nullptr, nullptr, F_CI | F_NOESC | F_NOSQ | F_FUNC},
    {L"F#", Fam::Generic, L"fs fsx fsi ml mli", L"fsharp fs ocaml ml",
     L"abstract and as assert base begin class default delegate do done downcast downto elif else end exception extern false finally for fun function global if in inherit inline interface internal lazy let match member module mutable namespace new not null of open or override private public rec return sig static struct then to true try type upcast use val void when while with yield async seq printfn",
     nullptr, L"//", nullptr, L"(*", L"*)", F_CHARLIT | F_CAPTYPE},
    {L"Haskell", Fam::Generic, L"hs lhs elm purs", L"haskell hs elm",
     L"case class data default deriving do else foreign if import in infix infixl infixr instance let module newtype of then type where qualified as hiding exposing port alias", nullptr,
     L"--", nullptr, L"{-", L"-}", F_CHARLIT | F_CAPTYPE},
    {L"Clojure", Fam::Generic, L"clj cljs cljc edn lisp lsp el scm ss rkt", L"clojure clj lisp scheme elisp racket",
     L"def defn defmacro defn- fn let if do loop recur when cond case and or not nil true false ns require import quote try catch finally throw lambda defun setq progn define",
     nullptr, L";", nullptr, nullptr, nullptr, F_LISP | F_NOSQ},
    {L"Elixir", Fam::Generic, L"ex exs eex heex", L"elixir ex",
     L"def defp defmodule defmacro defstruct defprotocol defimpl do end if else unless case cond fn when with for receive after try catch rescue raise import alias require use quote unquote true false nil and or not in",
     nullptr, L"#", nullptr, nullptr, nullptr, F_TRIPLE | F_AT | F_CAPTYPE},
    {L"Erlang", Fam::Generic, L"erl hrl", L"erlang erl",
     L"after and andalso band begin bnot bor bsl bsr bxor case catch cond div end fun if let not of or orelse receive rem try when xor module export import record define true false",
     nullptr, L"%", nullptr, nullptr, nullptr, F_NOSQ},
    {L"Nim", Fam::Generic, L"nim nims nimble", L"nim",
     L"addr and as asm bind block break case cast concept const continue converter defer discard distinct div do elif else end enum except export finally for from func if import in include interface is isnot iterator let macro method mixin mod nil not notin object of or out proc ptr raise ref return shl shr static template try tuple type using var when while xor yield true false",
     nullptr, L"#", nullptr, L"#[", L"]#", F_TRIPLE | F_CHARLIT | F_FUNC | F_CAPTYPE},
    {L"Zig", Fam::Generic, L"zig zon", L"zig",
     L"addrspace align allowzero and anyframe anytype asm async await break callconv catch comptime const continue defer else enum errdefer error export extern fn for if inline linksection noalias noinline nosuspend opaque or orelse packed pub resume return struct suspend switch test threadlocal try union unreachable usingnamespace var volatile while true false null undefined",
     L"u8 u16 u32 u64 usize i8 i16 i32 i64 isize f32 f64 bool void type anyerror", L"//", nullptr, nullptr, nullptr, F_CHARLIT | F_FUNC | F_AT},
    {L"Verilog", Fam::Generic, L"v sv svh vh", L"verilog systemverilog",
     L"module endmodule input output inout wire reg logic always always_ff always_comb assign begin end if else case endcase for while parameter localparam integer posedge negedge initial function endfunction task endtask generate endgenerate genvar typedef struct enum package endpackage import interface endinterface",
     nullptr, L"//", nullptr, L"/*", L"*/", F_PREPROC | F_NOSQ},
    {L"VHDL", Fam::Generic, L"vhd vhdl", L"vhdl",
     L"library use entity is port in out inout end architecture of signal begin process if then else elsif case when others loop for generate component map constant variable type subtype array range to downto std_logic std_logic_vector integer boolean natural rising_edge falling_edge and or not xor nand nor",
     nullptr, L"--", nullptr, nullptr, nullptr, F_CI | F_CHARLIT},
    {L"Tcl", Fam::Generic, L"tcl tk", L"tcl",
     L"proc set if else elseif for foreach while return puts expr switch break continue global upvar uplevel namespace package source incr list lindex llength lappend string",
     nullptr, L"#", nullptr, nullptr, nullptr, F_DOLLAR | F_NOSQ},
    {L"Assembly", Fam::Generic, L"asm s nasm masm inc", L"asm assembly nasm x86asm",
     L"mov movzx movsx push pop call ret jmp je jne jz jnz jg jge jl jle ja jae jb jbe cmp test add sub mul imul div idiv inc dec and or xor not shl shr sar lea nop int syscall section global extern db dw dd dq resb resw resd byte word dword qword ptr proc endp segment ends",
     L"rax rbx rcx rdx rsi rdi rbp rsp r8 r9 r10 r11 r12 r13 r14 r15 eax ebx ecx edx esi edi ebp esp ax bx cx dx al bl cl dl ah bh ch dh",
     L";", L"#", nullptr, nullptr, F_CI | F_NOSQ},
    {L"TeX", Fam::Generic, L"tex sty cls bib ltx dtx bbl", L"tex latex bibtex", nullptr, nullptr, L"%", nullptr, nullptr, nullptr,
     F_TEXCMD | F_NOSQ | F_NOESC},
    {L"Protobuf", Fam::Generic, L"proto", L"proto protobuf",
     L"syntax package import option message enum service rpc returns stream repeated optional required map oneof reserved extensions to max true false",
     L"double float int32 int64 uint32 uint64 sint32 sint64 fixed32 fixed64 sfixed32 sfixed64 bool string bytes",
     L"//", nullptr, L"/*", L"*/", F_CAPTYPE},
    {L"GraphQL", Fam::Generic, L"graphql gql graphqls", L"graphql gql",
     L"query mutation subscription fragment on type interface union enum scalar input extend schema directive implements true false null", nullptr,
     L"#", nullptr, nullptr, nullptr, F_DOLLAR | F_AT | F_CAPTYPE},
    {L"Ignore file", Fam::Generic, L"gitignore dockerignore npmignore eslintignore prettierignore hgignore p4ignore gcloudignore", nullptr,
     nullptr, nullptr, L"#", nullptr, nullptr, nullptr, F_NOSQ | F_NOESC},
};

const LangInfo* L_PlainProse = &kLangs[0];
const LangInfo* L_PlainMono = &kLangs[1];

using WordSet = std::unordered_set<std::wstring_view>;

struct Tables {
    std::vector<WordSet> kw, ty;
    std::unordered_map<std::wstring_view, const LangInfo*> byExt, byFence;
    Tables() {
        size_t n = sizeof(kLangs) / sizeof(kLangs[0]);
        kw.resize(n); ty.resize(n);
        auto split = [](const wchar_t* s, auto&& fn) {
            if (!s) return;
            const wchar_t* p = s;
            while (*p) {
                while (*p == L' ') ++p;
                const wchar_t* b = p;
                while (*p && *p != L' ') ++p;
                if (p > b) fn(std::wstring_view(b, p - b));
            }
        };
        for (size_t i = 0; i < n; ++i) {
            const LangInfo* L = &kLangs[i];
            split(L->kw, [&](std::wstring_view w) { kw[i].insert(w); });
            split(L->types, [&](std::wstring_view w) { ty[i].insert(w); });
            split(L->exts, [&](std::wstring_view w) { byExt.emplace(w, L); });
            split(L->fences, [&](std::wstring_view w) { byFence.emplace(w, L); });
            split(L->exts, [&](std::wstring_view w) { byFence.emplace(w, L); });
        }
    }
};
const Tables& T() { static const Tables t; return t; }   // magic static: thread-safe init
size_t IndexOf(const LangInfo* L) { return size_t(L - kLangs); }

inline bool IsDigit(wchar_t c) { return c >= L'0' && c <= L'9'; }
inline bool IsIdStart(wchar_t c) {
    return c == L'_' || (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= 0xC0 && IsCharAlphaW(c));
}
inline bool IsIdChar(wchar_t c) { return IsIdStart(c) || IsDigit(c); }
inline bool IsSpace(wchar_t c) { return c == L' ' || c == L'\t'; }
inline bool IsLispChar(wchar_t c) {
    return c == L'-' || c == L'?' || c == L'!' || c == L'*' || c == L'+' || c == L'<' || c == L'>' || c == L'=' || c == L'/';
}

bool Match(const wchar_t* s, size_t n, size_t i, const wchar_t* lit) {
    for (size_t k = 0; lit[k]; ++k)
        if (i + k >= n || s[i + k] != lit[k]) return false;
    return true;
}
bool MatchCI(const wchar_t* s, size_t n, size_t i, const wchar_t* lit) {
    for (size_t k = 0; lit[k]; ++k)
        if (i + k >= n || towlower(s[i + k]) != lit[k]) return false;
    return true;
}
size_t Find(const wchar_t* s, size_t n, size_t from, const wchar_t* lit) {
    size_t len = wcslen(lit);
    if (len == 0 || n < len) return SIZE_MAX;
    for (size_t i = from; i + len <= n; ++i)
        if (s[i] == lit[0] && Match(s, n, i, lit)) return i;
    return SIZE_MAX;
}

bool InSet(const WordSet& set, std::wstring_view w, bool ci) {
    if (set.empty()) return false;
    if (!ci) return set.count(w) != 0;
    wchar_t buf[48];
    if (w.size() >= 48) return false;
    for (size_t i = 0; i < w.size(); ++i) buf[i] = (w[i] >= L'A' && w[i] <= L'Z') ? wchar_t(w[i] + 32) : w[i];
    return set.count(std::wstring_view(buf, w.size())) != 0;
}

struct Emitter {
    std::vector<Token>* out;
    void operator()(size_t a, size_t b, TokKind k) const {
        if (out && b > a && k != TK_Text) out->push_back({uint32_t(a), uint32_t(b - a), k});
    }
};

// Number literal starting at i (caller checked). Returns end.
size_t ScanNumber(const wchar_t* s, size_t n, size_t i) {
    size_t e = i + 1;
    bool hex = s[i] == L'0' && e < n && (s[e] == L'x' || s[e] == L'X');
    while (e < n) {
        wchar_t d = s[e];
        if (IsIdChar(d) || d == L'.' || d == L'\'') {
            if (d == L'.' && e + 1 < n && s[e + 1] == L'.') break;   // ranges 0..10
            if (d == L'\'' && !(e + 1 < n && (IsDigit(s[e + 1]) || (hex && iswxdigit(s[e + 1]))))) break;
            ++e; continue;
        }
        if ((d == L'+' || d == L'-') && !hex && (s[e - 1] == L'e' || s[e - 1] == L'E')) { ++e; continue; }
        break;
    }
    return e;
}

// Quoted string starting at i (s[i] is the quote). Returns end (past the closing quote, or n).
size_t ScanString(const wchar_t* s, size_t n, size_t i, bool esc) {
    wchar_t q = s[i];
    size_t e = i + 1;
    while (e < n && s[e] != q) { if (esc && s[e] == L'\\') ++e; ++e; }
    return e < n ? e + 1 : n;
}

// ------------------------------------------------------------------ generic
void TokGeneric(const LangInfo* L, const wchar_t* s, size_t n, uint32_t& st, std::vector<Token>* out) {
    const Tables& t = T();
    size_t li = IndexOf(L);
    const WordSet& kw = t.kw[li];
    const WordSet& ty = t.ty[li];
    const uint32_t f = L->flags;
    const bool ci = (f & F_CI) != 0, esc = (f & F_NOESC) == 0;
    Emitter emit{out};
    size_t i = 0;

    // continue a construct from the previous line
    if (st == 1 && L->bclose) {
        size_t e = Find(s, n, 0, L->bclose);
        if (e == SIZE_MAX) { emit(0, n, TK_Comment); return; }
        e += wcslen(L->bclose);
        emit(0, e, TK_Comment);
        i = e;
    } else if (st == 2 || st == 3) {
        size_t e = Find(s, n, 0, st == 2 ? L"\"\"\"" : L"'''");
        if (e == SIZE_MAX) { emit(0, n, TK_String); return; }
        emit(0, e + 3, TK_String);
        i = e + 3;
    } else if (st == 4) {
        size_t e = 0;
        while (e < n && s[e] != L'`') { if (s[e] == L'\\') ++e; ++e; }
        if (e >= n) { emit(0, n, TK_String); return; }
        emit(0, e + 1, TK_String);
        i = e + 1;
    }
    st = 0;

    bool atStart = true;
    while (i < n) {
        wchar_t c = s[i];
        if (IsSpace(c)) { ++i; continue; }
        bool first = atStart;
        atStart = false;

        if (f & F_BATCH) {
            if (first && c == L'@') { ++i; atStart = true; continue; }
            if (first && (MatchCI(s, n, i, L"rem") && (i + 3 >= n || IsSpace(s[i + 3]))) ) { emit(i, n, TK_Comment); return; }
            if (first && Match(s, n, i, L"::")) { emit(i, n, TK_Comment); return; }
            if (first && c == L':') { emit(i, n, TK_Meta); return; }
        }
        // block comment
        if (L->bopen && Match(s, n, i, L->bopen) && (L->bopen[0] != L'=' || i == 0)) {
            size_t ol = wcslen(L->bopen);
            size_t e = Find(s, n, i + ol, L->bclose);
            if (e == SIZE_MAX) { emit(i, n, TK_Comment); st = 1; return; }
            e += wcslen(L->bclose);
            emit(i, e, TK_Comment);
            i = e;
            continue;
        }
        // line comments ('#' only at a word start: "$#", "a#b" and "${#x}" are not comments)
        auto lineComment = [&](const wchar_t* lc) {
            if (!lc || !(ci ? MatchCI(s, n, i, lc) : Match(s, n, i, lc))) return false;
            if (lc[0] == L'#' && i > 0 && (IsIdChar(s[i - 1]) || s[i - 1] == L'$' || s[i - 1] == L'{')) return false;
            if (ci && IsIdStart(lc[0]) && !first) return false;   // "rem " only at statement start
            return true;
        };
        if (lineComment(L->line1) || lineComment(L->line2)) { emit(i, n, TK_Comment); return; }
        if ((f & F_PREPROC) && first && c == L'#') {
            size_t e = i;
            while (e < n && !(s[e] == L'/' && e + 1 < n && (s[e + 1] == L'/' || s[e + 1] == L'*'))) ++e;
            emit(i, e, TK_Preproc);
            i = e;
            continue;
        }
        // strings
        if (c == L'"' || (c == L'\'' && !(f & F_NOSQ)) || (c == L'`' && (f & F_BACKTICK))) {
            if ((f & F_TRIPLE) && c != L'`' && i + 2 < n && s[i + 1] == c && s[i + 2] == c) {
                const wchar_t* q = c == L'"' ? L"\"\"\"" : L"'''";
                size_t e = Find(s, n, i + 3, q);
                if (e == SIZE_MAX) { emit(i, n, TK_String); st = c == L'"' ? 2 : 3; return; }
                emit(i, e + 3, TK_String);
                i = e + 3;
                continue;
            }
            if (c == L'\'' && (f & F_CHARLIT)) {
                size_t e = i + 1, lim = std::min(n, i + 12);
                while (e < lim && s[e] != L'\'') { if (s[e] == L'\\') ++e; ++e; }
                if (e >= lim || e == i + 1) { ++i; continue; }   // lifetime / apostrophe
                emit(i, e + 1, TK_String);
                i = e + 1;
                continue;
            }
            if (c == L'`') {
                size_t e = i + 1;
                while (e < n && s[e] != L'`') { if (s[e] == L'\\') ++e; ++e; }
                if (e >= n) { emit(i, n, TK_String); st = 4; return; }
                emit(i, e + 1, TK_String);
                i = e + 1;
                continue;
            }
            size_t e = ScanString(s, n, i, esc);
            emit(i, e, TK_String);
            i = e;
            continue;
        }
        // numbers
        if ((IsDigit(c) || (c == L'.' && i + 1 < n && IsDigit(s[i + 1]))) && (i == 0 || !IsIdChar(s[i - 1]))) {
            size_t e = ScanNumber(s, n, i);
            emit(i, e, TK_Number);
            i = e;
            continue;
        }
        if ((f & F_DOLLAR) && c == L'$' && i + 1 < n) {
            size_t e = i + 1;
            if (s[e] == L'{') { while (e < n && s[e] != L'}') ++e; e = std::min(e + 1, n); }
            else if (s[e] == L'(') { e = i + 2; emit(i, e, TK_Var); i = e; continue; }
            else if (IsIdChar(s[e])) {
                while (e < n && (IsIdChar(s[e]) || (s[e] == L':' && e + 1 < n && IsIdStart(s[e + 1]) && ci))) ++e;
            } else if (wcschr(L"@#?*!$-_0123456789", s[e])) ++e;
            else { ++i; continue; }
            emit(i, e, TK_Var);
            i = e;
            continue;
        }
        if ((f & F_PCTVAR) && c == L'%' && i + 1 < n) {
            size_t e = i + 1;
            if (s[e] == L'%') { ++e; while (e < n && (IsIdChar(s[e]) || s[e] == L'~')) ++e; }
            else if (s[e] == L'~' || IsDigit(s[e])) { while (e < n && (IsIdChar(s[e]) || s[e] == L'~')) ++e; }
            else {
                size_t k = e;
                while (k < n && s[k] != L'%' && !IsSpace(s[k])) ++k;
                if (k < n && s[k] == L'%') e = k + 1; else { ++i; continue; }
            }
            emit(i, e, TK_Var);
            i = e;
            continue;
        }
        if ((f & F_AT) && c == L'@' && i + 1 < n && IsIdStart(s[i + 1])) {
            size_t e = i + 1;
            while (e < n && (IsIdChar(s[e]) || s[e] == L'.')) ++e;
            emit(i, e, TK_Meta);
            i = e;
            continue;
        }
        if ((f & F_TEXCMD) && c == L'\\' && i + 1 < n) {
            size_t e = i + 1;
            while (e < n && iswalpha(s[e])) ++e;
            if (e == i + 1) ++e;
            emit(i, e, TK_Keyword);
            i = e;
            continue;
        }
        bool dashKw = (f & F_DASHKW) && c == L'-' && i + 1 < n && iswalpha(s[i + 1]) && (i == 0 || IsSpace(s[i - 1]));
        if (IsIdStart(c) || dashKw) {
            size_t e = i + 1;
            bool dashed = false;   // PowerShell Verb-Noun cmdlet names
            for (; e < n; ++e) {
                if (IsIdChar(s[e]) || ((f & F_LISP) && IsLispChar(s[e]))) continue;
                if ((f & F_DASHKW) && !dashKw && s[e] == L'-' && e + 1 < n && iswalpha(s[e + 1]) && iswupper(c)) { dashed = true; continue; }
                break;
            }
            std::wstring_view w(s + i, e - i);
            TokKind k = TK_Text;
            if (InSet(kw, w, ci)) k = TK_Keyword;
            else if (InSet(ty, w, ci)) k = TK_Type;
            else if (dashKw) k = TK_Attr;   // -Parameter
            else if (dashed) k = TK_Func;
            else {
                size_t j = e;
                while (j < n && IsSpace(s[j])) ++j;
                if ((f & F_FUNC) && j < n && s[j] == L'(') k = TK_Func;
                else if ((f & F_CAPTYPE) && iswupper(c)) {
                    for (wchar_t ch : w) if (iswlower(ch)) { k = TK_Type; break; }
                }
            }
            emit(i, e, k);
            i = e;
            continue;
        }
        ++i;
    }
}

// ------------------------------------------------------------------ JSON
void TokJson(const wchar_t* s, size_t n, uint32_t& st, std::vector<Token>* out) {
    Emitter emit{out};
    size_t i = 0;
    if (st == 1) {
        size_t e = Find(s, n, 0, L"*/");
        if (e == SIZE_MAX) { emit(0, n, TK_Comment); return; }
        emit(0, e + 2, TK_Comment);
        i = e + 2;
    }
    st = 0;
    while (i < n) {
        wchar_t c = s[i];
        if (c == L'"' || c == L'\'') {
            size_t e = ScanString(s, n, i, true), j = e;
            while (j < n && IsSpace(s[j])) ++j;
            emit(i, e, j < n && s[j] == L':' ? TK_Attr : TK_String);
            i = e;
        } else if (IsDigit(c) || (c == L'-' && i + 1 < n && IsDigit(s[i + 1]))) {
            size_t e = ScanNumber(s, n, i);
            emit(i, e, TK_Number);
            i = e;
        } else if (c == L'/' && i + 1 < n && s[i + 1] == L'/') {
            emit(i, n, TK_Comment); return;
        } else if (c == L'/' && i + 1 < n && s[i + 1] == L'*') {
            size_t e = Find(s, n, i + 2, L"*/");
            if (e == SIZE_MAX) { emit(i, n, TK_Comment); st = 1; return; }
            emit(i, e + 2, TK_Comment);
            i = e + 2;
        } else if (IsIdStart(c)) {
            size_t e = i + 1;
            while (e < n && IsIdChar(s[e])) ++e;
            std::wstring_view w(s + i, e - i);
            if (w == L"true" || w == L"false" || w == L"null") emit(i, e, TK_Keyword);
            else { size_t j = e; while (j < n && IsSpace(s[j])) ++j; if (j < n && s[j] == L':') emit(i, e, TK_Attr); }
            i = e;
        } else {
            if (c == L'{' || c == L'}' || c == L'[' || c == L']' || c == L':' || c == L',') emit(i, i + 1, TK_Punct);
            ++i;
        }
    }
}

// ------------------------------------------------------------------ XML / HTML
// state: 0 text, 1 comment, 2 inside a tag, 3 CDATA, 5/6 inside a "/' attribute value
void TokXml(const wchar_t* s, size_t n, uint32_t& st, std::vector<Token>* out) {
    Emitter emit{out};
    size_t i = 0;
    while (i < n) {
        switch (st) {
        case 1: case 3: {
            const wchar_t* end = st == 1 ? L"-->" : L"]]>";
            size_t e = Find(s, n, i, end);
            TokKind k = st == 1 ? TK_Comment : TK_String;
            if (e == SIZE_MAX) { emit(i, n, k); return; }
            emit(i, e + 3, k);
            i = e + 3;
            st = 0;
            break;
        }
        case 5: case 6: {
            wchar_t q = st == 5 ? L'"' : L'\'';
            size_t e = i;
            while (e < n && s[e] != q) ++e;
            if (e >= n) { emit(i, n, TK_String); return; }
            emit(i, e + 1, TK_String);
            i = e + 1;
            st = 2;
            break;
        }
        case 2: {
            wchar_t c = s[i];
            if (IsSpace(c) || c == L'=') { ++i; break; }
            if (c == L'>') { emit(i, i + 1, TK_Punct); ++i; st = 0; break; }
            if ((c == L'/' || c == L'?') && i + 1 < n && s[i + 1] == L'>') { emit(i, i + 2, TK_Punct); i += 2; st = 0; break; }
            if (c == L'"' || c == L'\'') { emit(i, i + 1, TK_String); ++i; st = c == L'"' ? 5 : 6; break; }
            size_t e = i;
            while (e < n && !IsSpace(s[e]) && s[e] != L'=' && s[e] != L'>' && s[e] != L'"' && s[e] != L'\'' &&
                   !(s[e] == L'/' && e + 1 < n && s[e + 1] == L'>'))
                ++e;
            if (e == i) ++e;
            emit(i, e, TK_Attr);
            i = e;
            break;
        }
        default: {
            // text: entities, then the next tag
            size_t e = i;
            while (e < n && s[e] != L'<') {
                if (s[e] == L'&') {
                    size_t k = e + 1;
                    while (k < n && k < e + 12 && (IsIdChar(s[k]) || s[k] == L'#')) ++k;
                    if (k < n && s[k] == L';') { emit(e, k + 1, TK_Var); e = k + 1; continue; }
                }
                ++e;
            }
            if (e >= n) return;
            i = e;
            if (Match(s, n, i, L"<!--")) { emit(i, i + 4, TK_Comment); i += 4; st = 1; break; }
            if (Match(s, n, i, L"<![CDATA[")) { emit(i, i + 9, TK_Meta); i += 9; st = 3; break; }
            wchar_t c1 = i + 1 < n ? s[i + 1] : 0;
            if (c1 == L'/' || c1 == L'?' || c1 == L'!' || IsIdStart(c1)) {
                size_t j = i + 1 + ((c1 == L'/' || c1 == L'?' || c1 == L'!') ? 1 : 0), k = j;
                while (k < n && (IsIdChar(s[k]) || s[k] == L':' || s[k] == L'-' || s[k] == L'.')) ++k;
                emit(i, j, TK_Punct);
                emit(j, k, (c1 == L'?' || c1 == L'!') ? TK_Meta : TK_Tag);
                i = k;
                st = 2;
            } else {
                ++i;
            }
        }
        }
    }
}

// JSON-ish scanning of a value (INI/TOML/YAML values): strings, numbers, booleans, comments.
void TokValue(const wchar_t* s, size_t n, size_t i, Emitter& emit, bool yamlPlain) {
    while (i < n) {
        wchar_t c = s[i];
        if (IsSpace(c)) { ++i; continue; }
        if ((c == L'#' || c == L';') && (i == 0 || IsSpace(s[i - 1]))) { emit(i, n, TK_Comment); return; }
        if (c == L'"' || c == L'\'') { size_t e = ScanString(s, n, i, c == L'"'); emit(i, e, TK_String); i = e; continue; }
        if (yamlPlain && (c == L'&' || c == L'*') && i + 1 < n && IsIdChar(s[i + 1])) {
            size_t e = i + 1; while (e < n && !IsSpace(s[e])) ++e; emit(i, e, TK_Meta); i = e; continue;
        }
        if (yamlPlain && c == L'!') { size_t e = i + 1; while (e < n && !IsSpace(s[e])) ++e; emit(i, e, TK_Type); i = e; continue; }
        if (c == L'[' || c == L']' || c == L'{' || c == L'}' || c == L',') { ++i; continue; }
        // a bare word / scalar up to a separator
        size_t e = i;
        while (e < n && !(IsSpace(s[e]) && e + 1 < n && (s[e + 1] == L'#' || s[e + 1] == L';')) &&
               !((s[e] == L',' || s[e] == L']' || s[e] == L'}') && !yamlPlain))
            ++e;
        while (e > i && IsSpace(s[e - 1])) --e;
        std::wstring_view w(s + i, e - i);
        bool num = !w.empty() && (IsDigit(w[0]) || ((w[0] == L'-' || w[0] == L'+' || w[0] == L'.') && w.size() > 1 && IsDigit(w[1])));
        if (num) for (wchar_t ch : w) if (!(IsIdChar(ch) || ch == L'.' || ch == L'-' || ch == L'+' || ch == L':')) { num = false; break; }
        wchar_t lw[8]{};
        if (w.size() < 8) for (size_t k = 0; k < w.size(); ++k) lw[k] = towlower(w[k]);
        std::wstring_view l(lw, w.size() < 8 ? w.size() : 0);
        bool kw = l == L"true" || l == L"false" || l == L"null" || l == L"yes" || l == L"no" || l == L"on" || l == L"off" || l == L"~" || l == L"none";
        if (num) emit(i, e, TK_Number);
        else if (kw) emit(i, e, TK_Keyword);
        else if (yamlPlain) emit(i, e, TK_String);
        i = std::max(e, i + 1);
    }
}

// ------------------------------------------------------------------ INI / TOML / properties
void TokIni(const LangInfo* L, const wchar_t* s, size_t n, std::vector<Token>* out) {
    Emitter emit{out};
    size_t i = 0;
    while (i < n && IsSpace(s[i])) ++i;
    if (i >= n) return;
    wchar_t c = s[i];
    if (c == L';' || c == L'#' || (c == L'!' && (L->flags & F_COLONKEY))) { emit(i, n, TK_Comment); return; }
    if (c == L'[') {
        size_t e = i;
        while (e < n && s[e] != L']') ++e;
        while (e < n && s[e] == L']') ++e;
        emit(i, e, TK_Tag);
        TokValue(s, n, e, emit, false);
        return;
    }
    size_t k = i;
    bool q = false;
    while (k < n) {
        if (s[k] == L'"') q = !q;
        else if (!q && (s[k] == L'=' || ((L->flags & F_COLONKEY) && s[k] == L':'))) break;
        ++k;
    }
    if (k < n) {
        size_t ke = k;
        while (ke > i && IsSpace(s[ke - 1])) --ke;
        emit(i, ke, TK_Attr);
        TokValue(s, n, k + 1, emit, false);
    } else {
        TokValue(s, n, i, emit, false);
    }
}

// ------------------------------------------------------------------ YAML
void TokYaml(const wchar_t* s, size_t n, std::vector<Token>* out) {
    Emitter emit{out};
    size_t i = 0;
    while (i < n && IsSpace(s[i])) ++i;
    if (i >= n) return;
    if (s[i] == L'#') { emit(i, n, TK_Comment); return; }
    if (i == 0 && (Match(s, n, 0, L"---") || Match(s, n, 0, L"..."))) { emit(0, n, TK_Meta); return; }
    while (i < n && s[i] == L'-' && (i + 1 == n || IsSpace(s[i + 1]))) {
        emit(i, i + 1, TK_Punct);
        i += 1;
        while (i < n && IsSpace(s[i])) ++i;
    }
    if (i >= n) return;
    // key?
    size_t k = i;
    if (s[k] == L'"' || s[k] == L'\'') k = ScanString(s, n, k, s[k] == L'"');
    while (k < n && !(s[k] == L':' && (k + 1 == n || IsSpace(s[k + 1]))) && !(s[k] == L'#' && k > 0 && IsSpace(s[k - 1]))) ++k;
    if (k < n && s[k] == L':') {
        emit(i, k, TK_Attr);
        i = k + 1;
    }
    TokValue(s, n, i, emit, true);
}

// ------------------------------------------------------------------ CSS / SCSS / LESS
// state: bit0 = inside /* */, bits 1.. = brace depth
void TokCss(const LangInfo* L, const wchar_t* s, size_t n, uint32_t& st, std::vector<Token>* out) {
    Emitter emit{out};
    bool inComment = st & 1;
    uint32_t depth = st >> 1;
    size_t i = 0;
    while (i < n) {
        if (inComment) {
            size_t e = Find(s, n, i, L"*/");
            if (e == SIZE_MAX) { emit(i, n, TK_Comment); break; }
            emit(i, e + 2, TK_Comment);
            i = e + 2;
            inComment = false;
            continue;
        }
        wchar_t c = s[i];
        if (IsSpace(c)) { ++i; continue; }
        if (Match(s, n, i, L"/*")) { inComment = true; emit(i, i + 2, TK_Comment); i += 2; continue; }
        if (L->line1 && Match(s, n, i, L->line1) && (i == 0 || s[i - 1] != L':')) { emit(i, n, TK_Comment); break; }
        if (c == L'{') { ++depth; ++i; continue; }
        if (c == L'}') { if (depth) --depth; ++i; continue; }
        if (c == L'"' || c == L'\'') { size_t e = ScanString(s, n, i, true); emit(i, e, TK_String); i = e; continue; }
        if (c == L'@') { size_t e = i + 1; while (e < n && (IsIdChar(s[e]) || s[e] == L'-')) ++e; emit(i, e, TK_Keyword); i = e; continue; }
        if (c == L'$' || (c == L'-' && i + 1 < n && s[i + 1] == L'-')) {
            size_t e = i + 1; while (e < n && (IsIdChar(s[e]) || s[e] == L'-')) ++e; emit(i, e, TK_Var); i = e; continue;
        }
        if (c == L'#' && i + 1 < n && IsIdChar(s[i + 1])) {
            size_t e = i + 1; while (e < n && (IsIdChar(s[e]) || s[e] == L'-')) ++e;
            emit(i, e, depth ? TK_Number : TK_Type); i = e; continue;
        }
        if (IsDigit(c) || ((c == L'.' || c == L'-') && i + 1 < n && IsDigit(s[i + 1]))) {
            size_t e = i + 1; while (e < n && (IsIdChar(s[e]) || s[e] == L'.' || s[e] == L'%')) ++e;
            emit(i, e, TK_Number); i = e; continue;
        }
        if (c == L'.' && i + 1 < n && (IsIdStart(s[i + 1]) || s[i + 1] == L'-')) {
            size_t e = i + 1; while (e < n && (IsIdChar(s[e]) || s[e] == L'-')) ++e; emit(i, e, TK_Type); i = e; continue;
        }
        if (c == L':' && !depth) {
            size_t e = i + 1; while (e < n && (s[e] == L':' || IsIdChar(s[e]) || s[e] == L'-')) ++e; emit(i, e, TK_Meta); i = e; continue;
        }
        if (c == L'!' && Match(s, n, i, L"!important")) { emit(i, i + 10, TK_Keyword); i += 10; continue; }
        if (IsIdStart(c) || c == L'-') {
            size_t e = i + 1; while (e < n && (IsIdChar(s[e]) || s[e] == L'-')) ++e;
            size_t j = e; while (j < n && IsSpace(s[j])) ++j;
            TokKind k = TK_Text;
            if (depth) {
                if (j < n && s[j] == L':' && !(j + 1 < n && s[j + 1] == L':')) {
                    // property, unless this is a nested selector like "a:hover {"
                    size_t q = j;
                    while (q < n && s[q] != L';' && s[q] != L'{' && s[q] != L'}') ++q;
                    k = (q < n && s[q] == L'{') ? TK_Tag : TK_Attr;
                } else if (e < n && s[e] == L'(') k = TK_Func;
            } else {
                k = TK_Tag;
            }
            emit(i, e, k);
            i = e;
            continue;
        }
        ++i;
    }
    st = (depth << 1) | (inComment ? 1u : 0u);
}

// ------------------------------------------------------------------ diff
void TokDiff(const wchar_t* s, size_t n, std::vector<Token>* out) {
    Emitter emit{out};
    if (!n) return;
    if (Match(s, n, 0, L"+++") || Match(s, n, 0, L"---") || Match(s, n, 0, L"diff ") || Match(s, n, 0, L"index ")) emit(0, n, TK_Keyword);
    else if (Match(s, n, 0, L"@@")) emit(0, n, TK_Meta);
    else if (s[0] == L'+' || s[0] == L'>') emit(0, n, TK_Added);
    else if (s[0] == L'-' || s[0] == L'<') emit(0, n, TK_Removed);
}

// ------------------------------------------------------------------ logs (and subtitles)
void TokLog(const wchar_t* s, size_t n, std::vector<Token>* out) {
    Emitter emit{out};
    size_t i = 0;
    // leading timestamp: digits plus - : . / T Z , + and spaces between date and time
    {
        size_t e = 0, digits = 0;
        bool sep = false;
        if (n && s[0] == L'[') ++e;
        while (e < n) {
            wchar_t c = s[e];
            if (IsDigit(c)) { ++digits; ++e; continue; }
            if (c == L'-' || c == L':' || c == L'.' || c == L'/' || c == L',' || c == L'T' || c == L'Z' || c == L'+') { sep = true; ++e; continue; }
            if (c == L' ' && e + 1 < n && IsDigit(s[e + 1]) && digits >= 4) { ++e; continue; }
            break;
        }
        if (e < n && s[e] == L']' && s[0] == L'[') ++e;
        if (digits >= 6 && sep) { emit(0, e, TK_Comment); i = e; }
    }
    while (i < n) {
        wchar_t c = s[i];
        if (c == L'"') { size_t e = ScanString(s, n, i, true); emit(i, e, TK_String); i = e; continue; }
        if (IsIdStart(c) && (i == 0 || !IsIdChar(s[i - 1]))) {
            size_t e = i + 1;
            while (e < n && IsIdChar(s[e])) ++e;
            size_t len = e - i;
            if (len >= 3 && len <= 9) {
                wchar_t w[10];
                for (size_t k = 0; k < len; ++k) w[k] = towupper(s[i + k]);
                std::wstring_view v(w, len);
                bool allUpper = true;
                for (size_t k = 0; k < len; ++k) if (iswlower(s[i + k])) { allUpper = false; break; }
                // lower-case "error" in prose is common; only Capitalized / UPPER words count
                if (allUpper || iswupper(s[i])) {
                    if (v == L"ERROR" || v == L"ERR" || v == L"FATAL" || v == L"CRIT" || v == L"CRITICAL" || v == L"SEVERE" ||
                        v == L"FAIL" || v == L"FAILED" || v == L"EXCEPTION" || v == L"PANIC")
                        emit(i, e, TK_Error);
                    else if (v == L"WARN" || v == L"WARNING")
                        emit(i, e, TK_Warn);
                    else if (v == L"INFO" || v == L"NOTICE")
                        emit(i, e, TK_Keyword);
                    else if (v == L"DEBUG" || v == L"TRACE" || v == L"VERBOSE" || v == L"DBG")
                        emit(i, e, TK_Comment);
                }
            }
            i = e;
            continue;
        }
        ++i;
    }
}

// ------------------------------------------------------------------ markdown source (fallback view)
void TokMarkdownSrc(const wchar_t* s, size_t n, uint32_t& st, std::vector<Token>* out) {
    Emitter emit{out};
    size_t i = 0;
    while (i < n && IsSpace(s[i])) ++i;
    if (Match(s, n, i, L"```") || Match(s, n, i, L"~~~")) { emit(0, n, TK_String); st = st ? 0 : 1; return; }
    if (st) { emit(0, n, TK_String); return; }
    if (i < n && s[i] == L'#') emit(0, n, TK_Keyword);
    else if (i < n && s[i] == L'>') emit(0, n, TK_Comment);
    else if (i + 1 < n && (s[i] == L'-' || s[i] == L'*' || s[i] == L'+') && s[i + 1] == L' ') emit(i, i + 1, TK_Punct);
}

} // namespace

// ------------------------------------------------------------------ public API
const LangInfo* LangPlain() { return L_PlainProse; }

const LangInfo* LangForFile(const std::wstring& ext, const std::wstring& lowerName) {
    const Tables& t = T();
    struct NameMap { const wchar_t* name; const wchar_t* ext; };
    static const NameMap names[] = {
        {L"makefile", L"mk"}, {L"gnumakefile", L"mk"}, {L"dockerfile", L"dockerfile"}, {L"containerfile", L"dockerfile"},
        {L"cmakelists.txt", L"cmake"}, {L"vagrantfile", L"rb"}, {L"gemfile", L"rb"}, {L"rakefile", L"rb"},
        {L"podfile", L"rb"}, {L"jenkinsfile", L"groovy"}, {L"build", L"bzl"}, {L"workspace", L"bzl"},
        {L".bashrc", L"sh"}, {L".zshrc", L"sh"}, {L".profile", L"sh"}, {L".gitignore", L"gitignore"},
        {L".env", L"env"}, {L"procfile", L"yaml"},
    };
    for (auto& m : names)
        if (lowerName == m.name) { auto it = t.byExt.find(m.ext); if (it != t.byExt.end()) return it->second; }
    if (lowerName.rfind(L"dockerfile.", 0) == 0 || lowerName.rfind(L"makefile.", 0) == 0) {
        auto it = t.byExt.find(lowerName[0] == L'd' ? L"dockerfile" : L"mk");
        if (it != t.byExt.end()) return it->second;
    }
    if (lowerName.rfind(L".env.", 0) == 0) { auto it = t.byExt.find(L"env"); if (it != t.byExt.end()) return it->second; }
    auto it = t.byExt.find(ext);
    return it != t.byExt.end() ? it->second : L_PlainProse;
}

const LangInfo* LangForFence(const std::wstring& info) {
    std::wstring w;
    for (wchar_t c : info) {
        if (IsSpace(c) || c == L'{' || c == L',') break;
        w += (wchar_t)towlower(c);
    }
    if (w.empty()) return nullptr;
    auto it = T().byFence.find(w);
    return it != T().byFence.end() ? it->second : nullptr;
}

const wchar_t* LangName(const LangInfo* l) { return l ? l->name : L"Text"; }
bool LangHighlights(const LangInfo* l) { return l && l->fam != Fam::Plain; }
bool LangProse(const LangInfo* l) { return l && (l->flags & F_PROSE) && l->fam == Fam::Plain; }
bool LangStateful(const LangInfo* l) {
    if (!l) return false;
    switch (l->fam) {
    case Fam::Generic: return l->bopen || (l->flags & (F_TRIPLE | F_BACKTICK));
    case Fam::Json: case Fam::Xml: case Fam::Css: case Fam::Markdown: return true;
    default: return false;
    }
}

void Tokenize(const LangInfo* l, const wchar_t* s, size_t n, uint32_t& state, std::vector<Token>* out) {
    if (!l) return;
    switch (l->fam) {
    case Fam::Plain: return;
    case Fam::Generic: TokGeneric(l, s, n, state, out); return;
    case Fam::Json: TokJson(s, n, state, out); return;
    case Fam::Xml: TokXml(s, n, state, out); return;
    case Fam::Ini: TokIni(l, s, n, out); return;
    case Fam::Yaml: TokYaml(s, n, out); return;
    case Fam::Css: TokCss(l, s, n, state, out); return;
    case Fam::Diff: TokDiff(s, n, out); return;
    case Fam::Log: TokLog(s, n, out); return;
    case Fam::Markdown: TokMarkdownSrc(s, n, state, out); return;
    }
}

D2D1_COLOR_F TokenColor(TokKind k, bool dark) {
    static const uint32_t darkPal[TK_Count] = {
        0xD4D4D4, 0x569CD6, 0x4EC9B0, 0xDCDCAA, 0xCE9178, 0xB5CEA8, 0x6A9955, 0xC586C0,
        0x569CD6, 0x9CDCFE, 0x9CDCFE, 0x8C8C8C, 0x89D185, 0xF48771, 0xC586C0, 0xF14C4C, 0xD7BA7D};
    static const uint32_t lightPal[TK_Count] = {
        0x1A1A1A, 0x0000FF, 0x267F99, 0x795E26, 0xA31515, 0x098658, 0x008000, 0xAF00DB,
        0x800000, 0x0451A5, 0x001080, 0x737373, 0x22863A, 0xB31D28, 0xAF00DB, 0xCD3131, 0x9A6700};
    return Hex((dark ? darkPal : lightPal)[k]);
}

} // namespace docs
} // namespace glimpse
