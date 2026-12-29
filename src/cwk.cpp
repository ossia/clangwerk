// cwk: fast C++ builds for quick iteration, made from Clang, TPDE and mold.
//
//   cwk [-j N] [-o app] [-objdir DIR] [-v] [-once] [-exact] [-fresh] -- <clang flags> a.cc b.cc ... [libraries]
//   cwk -stop [-objdir DIR]
//
// C files (*.c) share headers with each other and compile whole. In a C++ program, a second server has them.
//
// With -fresh, nothing from earlier builds is used.
//
// With --target=x86_64-w64-mingw32 among the flags it builds Windows programs: LLVM makes the objects and lld links
// them, as TPDE and mold write ELF only, and each file compiles as a whole.
//
// The first call starts a server. Calling the same command again compiles only what changed, and
// links. Three kinds of process do the work:
//
// - The server knows the files, what they depend on, and the layers. It parses nothing.
// - A layer is a Clang process that has read some shared headers and worked out their templates.
//   Layer 0 has read none. Each next layer is a fork of the one before that has read more: first the
//   headers that most files include, last the ones that changed lately. When a header changes, the
//   layers from that header on are replaced, and the ones before it stay.
// - A compiler is a fork of a layer that parses one file and writes its object. The file finds the
//   shared headers already read, as with a precompiled header.
//
// A file that may not fit the shared headers compiles from layer 0, as with plain Clang.
//
// Functions from headers are compiled once for the program: the first file to generate one claims it, and
// the others only declare it.
//
// When a header changes, only the files that mention what changed compile before the answer (names.h).
// The others that depend on it compile right after. With -exact, all of them compile before it.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <semaphore.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <execinfo.h>
#include <unistd.h>

#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/GlobalDecl.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/CodeGen/BackendUtil.h"
#include "clang/CodeGen/CodeGenAction.h"
#include "clang/CodeGen/ModuleBuilder.h"
#include "clang/Driver/CreateInvocationFromArgs.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Frontend/MultiplexConsumer.h"
#include "clang/Frontend/TextDiagnosticPrinter.h"
#include "clang/Lex/HeaderSearch.h"
#include "clang/Lex/PPCallbacks.h"
#include "clang/Lex/Pragma.h"
#include "clang/Lex/Preprocessor.h"
#include "clang/Sema/Sema.h"
#include "clang/Sema/TemplateInstCallback.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/IR/Module.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Signals.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"
#include "llvm/TargetParser/Host.h"
#include "spdlog/spdlog.h"
#include "tpde-llvm/LLVMCompiler.hpp"

namespace llvm {
extern bool FoldingSetSparse; // patches/0002
}
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/Support/xxhash.h"
#ifndef CWK_SYSTEM_MALLOC
#include "memory.h"
#endif
#include "coff.h"
#include "names.h"
#include "part.h"
#include "start_up.h"

using namespace clang;
using std::string;
using std::vector;
using Paths = std::set<string>;

static double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static int64_t clock_ns() { return std::chrono::system_clock::now().time_since_epoch() / std::chrono::nanoseconds(1); }

struct Stamp {
  int64_t time = -1, size = -1;
  uint64_t text = 0; // a hash of the content, once known
  bool operator==(const Stamp &o) const { return time == o.time && size == o.size; }
};
static Stamp stamp(const string &path) {
  struct stat st;
  if (stat(path.c_str(), &st)) return {};
  return {st.st_mtim.tv_sec * 1000000000ll + st.st_mtim.tv_nsec, st.st_size, 0};
}

// Whether the object matches the source. Unconfirmed: a header changed, but by name the change does not
// reach this file, or the file has only a part compiled. The server compiles it again after the answer.
enum Built : char { No, Unconfirmed, Yes };

struct File {
  string path;
  Paths deps;                    // every file it depends on, itself included
  Built built = No;
  int proven = -1;               // the generation of layers it last compiled with
  int proven_layer = 0;
  Paths avoid;                   // shared headers that do not fit it
  bool cut = false;              // functions were taken out of its object
  bool base = false;             // objdir/N.text is what the object was made from, and nothing else changed (part.h)
  // Made: the program has the last object of this file and beside it only the functions that changed since (part.h).
  // Comments: only comments changed since the last object.
  // Shares: the program has one object for each share of the file.
  enum Part : char { None, Made, Comments, Shares } part = None;
  unsigned shares = 1, first_unit = 0;
  bool divisible = true;         // a share of it will do
  Paths items;                   // the headers it includes outside of any #if, as #include arguments
  Paths waits;                   // shared headers that bring in something that it reaches, directly or not
};

constexpr int max_layers = 16;
// Same: compiled, and the object did not change. Replacing: about to put the new object in place. Whole: a part of the
// file will not do. Asked: the server asks for a part.
enum State : char { Unknown, Done, Same, Replacing, Failed, Unsafe, Whole, Asked };
constexpr int max_jobs = 1024;
// Several compilers can share a large file. Each of them is a unit, with a number that follows those of the files.
constexpr unsigned max_units = 4096, max_splits = 1024, max_shares = 8, max_chunks = 8 * max_shares;
struct Unit {
  unsigned file, split;
  unsigned char number, of; // which share, of how many
};
struct Shared {
  Unit units[max_units];
  // The share that has the functions of each piece of a file, + 1. The first one to get there takes them.
  std::atomic<unsigned char> chunks[max_splits][max_chunks];
  std::atomic<unsigned> next[max_layers];
  std::atomic<bool> background, cancel;
  sem_t slots; // how many more compilers may run, over all layers
  std::atomic<pid_t> running[max_layers][max_jobs]; // the compilers
  std::atomic<char> state[1]; // one for each file and unit
};

// Which file emits each function that several files share. The key is a hash of the linker name.
struct Claims {
  std::atomic<uint64_t> *keys = nullptr;
  // The file + 1, or 0 for none. With `common` if a compiler had the function to emit, so that others may too.
  std::atomic<unsigned> *owners = nullptr;
  static constexpr unsigned common = 1u << 31;
  static unsigned file(unsigned owner) { return owner & ~common; }
  size_t slots = 0;

  void init(size_t files) {
    slots = llvm::PowerOf2Ceil(std::max<size_t>(1 << 18, files * 512));
    void *room = mmap(nullptr, slots * (sizeof *keys + sizeof *owners), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (room == MAP_FAILED) perror("cwk"), _exit(1);
    keys = static_cast<std::atomic<uint64_t> *>(room);
    owners = reinterpret_cast<std::atomic<unsigned> *>(keys + slots);
  }
  static uint64_t key(llvm::StringRef name) { return std::max<uint64_t>(1, llvm::xxh3_64bits(name)); }

  // The owner of a function, or null if the table has no room or no such key.
  std::atomic<unsigned> *find(uint64_t key, bool add) {
    for (size_t i = key, n = 0; n < 64; ++i, ++n) {
      auto &k = keys[i & (slots - 1)];
      uint64_t old = k;
      if (old == 0 && !add) return nullptr;
      if (old == key || (old == 0 && (k.compare_exchange_strong(old, key) || old == key))) return &owners[i & (slots - 1)];
    }
    return nullptr;
  }
  void give(std::atomic<unsigned> &o, unsigned owner) { o = (o & common) | owner; }
  // Whether this file should emit the function. It claims it if nobody has. For a unit, `whole` is its file, which it
  // can take over from.
  bool take(uint64_t key, unsigned file, bool compiler, unsigned whole) {
    auto *o = find(key, true);
    if (!o) return true;
    unsigned old = *o;
    while (!Claims::file(old) || (whole != file && Claims::file(old) == whole + 1))
      if (o->compare_exchange_weak(old, (file + 1) | (compiler ? common : old))) return true;
    if (compiler && !(old & common)) o->fetch_or(common);
    return Claims::file(old) == file + 1;
  }
};

struct Times {
  double start, end;
  int layer;
  double user, kernel;
  long faults;
};

struct Layer {
  pid_t pid = -1;
  int pidfd = -1;
  bool ready = false, popular = false, bodies = false;
  bool compiling = false; // it does not listen until it has answered
  int64_t began = 0;
  vector<string> items; // what it includes, one #include argument each
  Paths headers;        // the files it was the first to read
};

constexpr int restart = 100; // reply: this server does not fit the command

// The Clang side of patches/0003.
namespace clang {
extern bool (*EmittedElsewhere)(llvm::StringRef MangledName);
extern void (*InstantiateNow)(FunctionDecl *FD);
extern void (*ParseNow)(FunctionDecl *FD);
extern bool DelayInlineBodies;
extern bool InferNoThrow;
} // namespace clang

static struct {
  // Options
  unsigned jobs = std::max(1l, sysconf(_SC_NPROCESSORS_ONLN));
  string out = "a.out", objdir = "cwk.o";
  vector<string> flags;
  vector<string> libraries;      // what the linker gets after the objects
  bool verbose = false, once = false, exact = false;
  bool c = false;                // the files are C
  bool list_only = false;        // instead of a program, write the list of its objects to `out`
  vector<string> c_part;         // the command for the C files of a C++ program: a server of their own compiles them
  uint64_t key = 0;
  bool windows = false;          // the program is for Windows, with COFF objects

  // All processes
  vector<File> files;
  Shared *shared = nullptr;
  Times *times = nullptr; // one for each file
  Claims claims;
  int pipes[max_layers][2]; // server end, layer end

  // Server
  vector<Layer> layers;
  std::map<string, vector<string>> graph; // file to the files it includes
  std::map<string, string> item_path;
  bool idle = false;             // between two calls
  bool store_bodies = !getenv("CWK_DUPLICATES") && !getenv("CWK_BODIES");
  std::unordered_map<string, Stamp> stamps;
  struct Group {
    vector<string> items;
    bool popular;
  };
  vector<Group> groups; // still to load
  Paths dropped;        // items that do not compile together with the others
  int generation = 0, listener = -1, client = -1;
  NameIndex names_of;
  Paths library; // library headers whose names are known
  vector<std::pair<int, vector<unsigned>>> confirming; // files compiling after the answer, by layer
  std::set<int> confirming_layers;                     // those that have not finished
  struct Symbol {
    vector<NameIndex::Id> names;
    uint64_t key = 0;
    std::set<unsigned> files; // those whose objects define it
    std::set<unsigned> users; // those whose objects only declare it
    std::set<unsigned> cannot; // those that turned out not to have the body
  };
  llvm::StringMap<Symbol> symbols;
  struct Object {
    vector<string> defines, uses; // its symbols
    vector<string> inlined;       // functions that are part of its code even without optimization
    vector<uint64_t> shared;      // the functions it has for all files, sorted
    size_t size = 0;
  };
  vector<Object> objects;
  struct Inlined {
    vector<NameIndex::Id> names;
    std::set<unsigned> files;
  };
  std::unordered_map<string, Inlined> inlined;
  NameIndex::Reach reach;         // of the changes since every file was last up to date
  vector<unsigned> learn;         // files whose names and symbols to read
  std::set<string> orphans;       // functions that may have lost their only definition
  std::set<unsigned> needed;      // unconfirmed files that have to supply a function that no other file has now
  std::map<string, unsigned> given; // functions that were given to another file, which must still show that it has them
  bool symbols_known = false, stale_claims = false;
  unsigned units = 0, splits = 0; // used by this build
  std::set<unsigned> undivided;   // files that this build compiles whole
  bool linked = false, unsaved = false;
  bool backed_up = false; // the backup has the same objects as objdir
  vector<unsigned> compiled; // by the last build
  int64_t began = 0;         // when it began
  Stamp program; // the program as linked
  double start = 0;

  // Layers and compilers
  CompilerInstance *ci = nullptr;
  int layer = -1;
  pid_t next_layer = -1;
  double step_began = now();
  bool collapsed = false; // the memory is on large pages
  FileID items_file;
  bool in_bodies = false;
  bool parse_bodies = false; // this layer parses the function bodies that the ones below have only stored
  int bad_item = -1;
  Paths headers, new_headers; // read so far, and read by this layer
  string edges;               // who includes whom, for the server
  llvm::DenseSet<const IdentifierInfo *> names;

  // Compilers
  int file = -1, unit = -1;
  Paths included;
  llvm::DenseSet<FileID> used;
  FileID first;
  ASTContext *ast = nullptr;
  Scope *scope = nullptr; // the outermost one
} g;

// In a compiler that only compiles the functions that changed.
static struct {
  bool on = false;
  llvm::StringRef text;
  string base; // the text that the last object was made from
  vector<part::Hunk> hunks;
  vector<bool> found; // hunks that are in a function
  struct Function {
    FunctionDecl *decl;
    part::Range range;
  };
  vector<Function> functions;
  llvm::StringMap<bool> names; // linker names of these functions
  llvm::StringMap<string> twins; // constructors and destructors that are the same as another one
  part::Object old;
  bool other_errors = false; // errors outside of these functions
} changes;

static string object(unsigned i, const char *ext = ".o") { return g.objdir + "/" + std::to_string(i) + ext; }

// In a compiler that has a share of a file.
static struct {
  bool on = false;
  Unit unit;
  size_t size;                      // of the file
  vector<FunctionDecl *> functions; // of this share
  llvm::StringMap<bool> names, hidden, computed;
  llvm::StringMap<string> twins;
} share;

static unsigned file_of(unsigned unit) { return unit < g.files.size() ? unit : g.shared->units[unit - g.files.size()].file; }
static string share_ext(unsigned number, const char *ext) { return ".s" + std::to_string(number) + ext; }
// What a compiler writes about a file, or about a share of it.
static string output(unsigned unit, const char *ext) {
  if (unit < g.files.size()) return object(unit, ext);
  Unit &u = g.shared->units[unit - g.files.size()];
  return object(u.file, share_ext(u.number, ext).c_str());
}

[[noreturn]] static void whole_file(const char *why) {
  if (g.verbose) fprintf(stderr, "cwk: the whole file: %s\n", why);
  g.shared->state[g.unit] = Whole;
  fflush(nullptr);
  _exit(0);
}


static void note(const char *what, double since) {
  if (g.verbose) fprintf(stderr, "cwk: %-22s %.3f s\n", what, now() - since);
}

static bool write_file(const string &path, const char *data, size_t n) {
  int fd = open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
  while (fd >= 0 && n) {
    ssize_t k = ::write(fd, data, n);
    if (k <= 0) return close(fd), false;
    data += k, n -= k;
  }
  return fd >= 0 && close(fd) == 0;
}
static string read_file(const string &path) {
  std::ifstream f(path, std::ios::binary);
  std::ostringstream s;
  s << f.rdbuf();
  return s.str();
}

static void start_process() {
#ifndef CWK_SYSTEM_MALLOC
  memory::start_process();
#endif
}

static pid_t run(const vector<string> &cmd, const string &messages = "") {
  vector<char *> argv;
  for (auto &s : cmd) argv.push_back(const_cast<char *>(s.c_str()));
  argv.push_back(nullptr);
  fflush(nullptr);
  pid_t p = fork();
  if (p == 0) {
    unsetenv("GLIBC_TUNABLES");
    if (int fd = messages.empty() ? -1 : open(messages.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644); fd >= 0) dup2(fd, 1), dup2(fd, 2);
    execvp(argv[0], argv.data());
    perror(argv[0]);
    _exit(127);
  }
  return p;
}
static bool wait_ok(pid_t p, rusage *use = nullptr) {
  int st = 0;
  while (wait4(p, &st, 0, use) < 0 && errno == EINTR) {}
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

// ---------------------------------------------------------------------------------------------
// Profile: CWK_PROFILE=all or CWK_PROFILE=user, with -once. Every few milliseconds of CPU time, a
// layer or compiler notes its call chain. The difference between the two runs is the work of the kernel.
// The result goes to objdir/samples: words of 64 bits, each sample being its length, 1 for a
// compiler, and the chain from the inside out. The first word is the address of run_clang, to find where
// the program was loaded.

namespace profile {
constexpr size_t words = size_t(1) << 27;
struct Samples {
  std::atomic<size_t> next;
  uint64_t at[1];
};
static Samples *samples = nullptr;
static int timer = ITIMER_PROF;

static void take(int, siginfo_t *, void *) {
  int saved = errno;
  void *chain[250];
  int n = backtrace(chain, 250);
  if (size_t k = samples->next.fetch_add(n + 2); k + n + 2 < words) {
    samples->at[k] = n, samples->at[k + 1] = g.file >= 0;
    for (int i = 0; i < n; ++i) samples->at[k + 2 + i] = reinterpret_cast<uint64_t>(chain[i]);
  }
  errno = saved;
}

// Timers do not survive a fork, so every process starts its own.
static void start() {
  if (!samples) return;
  itimerval every{{0, 4000}, {0, 4000}};
  setitimer(timer == ITIMER_PROF ? ITIMER_PROF : ITIMER_VIRTUAL, &every, nullptr);
}

static void init() {
  const char *kind = getenv("CWK_PROFILE");
  if (!kind) return;
  samples = static_cast<Samples *>(mmap(nullptr, words * 8 + 64, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
  timer = string(kind) == "user" ? ITIMER_VIRTUAL : ITIMER_PROF;
  void *warm[4];
  backtrace(warm, 4); // the first call sets up the unwinder, which a signal handler must not do
  struct sigaction a{};
  a.sa_sigaction = take, a.sa_flags = SA_RESTART | SA_SIGINFO;
  sigaction(timer == ITIMER_PROF ? SIGPROF : SIGVTALRM, &a, nullptr);
}

static void save(uint64_t main_address) {
  if (!samples) return;
  int fd = open((g.objdir + "/samples").c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
  size_t n = std::min(samples->next.load(), words) * 8;
  bool ok = ::write(fd, &main_address, 8) == 8;
  for (size_t done = 0; ok && done < n;) {
    ssize_t k = ::write(fd, reinterpret_cast<char *>(samples->at) + done, n - done);
    if (k <= 0) break;
    done += k;
  }
  close(fd);
  // Where the shared libraries are, to name their functions too.
  string maps = read_file("/proc/self/maps");
  write_file(g.objdir + "/samples.maps", maps.data(), maps.size());
}
} // namespace profile

// ---------------------------------------------------------------------------------------------
// Compilers: one file

static string path_of(const FileEntry &F) { return F.tryGetRealPathName().str(); }

// The shared headers were read before this file. That is only right if the file does not define a
// macro that they mention before it includes one of them. Such a file goes to layer 0.
struct SharedHeaderGuard : PPCallbacks {
  SourceManager &SM;
  bool risky = false;
  SharedHeaderGuard(SourceManager &SM) : SM(SM) {}
  void macro(const Token &Name) {
    if (SM.getFileID(Name.getLocation()) == g.first && g.names.contains(Name.getIdentifierInfo())) risky = true;
  }
  void use(const MacroDefinition &MD) {
    if (const MacroInfo *I = MD.getMacroInfo()) g.used.insert(SM.getFileID(I->getDefinitionLoc()));
  }
  void MacroDefined(const Token &Name, const MacroDirective *) override { macro(Name); }
  void MacroUndefined(const Token &Name, const MacroDefinition &, const MacroDirective *) override { macro(Name); }
  void MacroExpands(const Token &, const MacroDefinition &MD, SourceRange, const MacroArgs *) override { use(MD); }
  void Defined(const Token &, const MacroDefinition &MD, SourceRange) override { use(MD); }
  void Ifdef(SourceLocation, const Token &, const MacroDefinition &MD) override { use(MD); }
  void Ifndef(SourceLocation, const Token &, const MacroDefinition &MD) override { use(MD); }
  void InclusionDirective(SourceLocation Loc, const Token &, StringRef, bool, CharSourceRange, OptionalFileEntryRef F,
                          StringRef, StringRef, const Module *, bool, SrcMgr::CharacteristicKind) override {
    if (!F) return;
    string to = path_of(F->getFileEntry());
    g.included.insert(to);
    if (start_up::on) start_up::arrivals.push_back({Loc, to});
    if (!risky || SM.getFileID(Loc) != g.first || !g.headers.count(to)) return;
    g.shared->state[g.unit] = Unsafe;
    _exit(0);
  }
};

// Finds the headers whose declarations a file uses. A file sees all shared headers, so it can use one
// that it does not include, and must then compile again when that header changes.
struct UsedHeaders : RecursiveASTVisitor<UsedHeaders> {
  SourceManager &SM;
  UsedHeaders(SourceManager &SM) : SM(SM) {}
  void use(const Decl *D) {
    if (D && D->getLocation().isValid()) g.used.insert(SM.getFileID(SM.getExpansionLoc(D->getLocation())));
  }
  bool VisitDeclRefExpr(DeclRefExpr *E) { return use(E->getDecl()), use(E->getFoundDecl()), true; }
  bool VisitMemberExpr(MemberExpr *E) { return use(E->getMemberDecl()), true; }
  bool VisitCXXConstructExpr(CXXConstructExpr *E) { return use(E->getConstructor()), true; }
  bool VisitTypeLoc(TypeLoc TL) {
    QualType T = TL.getType();
    if (T.isNull()) return true;
    if (auto *A = T->getAs<TypedefType>()) use(A->getDecl());
    if (auto *A = T->getAs<TemplateSpecializationType>()) use(A->getTemplateName().getAsTemplateDecl());
    if (TagDecl *D = T->getAsTagDecl()) use(D), use(D->getDefinition());
    return true;
  }
};

// The steps that Clang takes at the end of a file. Done once for the shared headers.
static void finish_templates(Sema &S) {
  do {
    S.DefineUsedVTables();
    S.PerformPendingInstantiations();
  } while (!S.PendingInstantiations.empty());
}

// Clang calls these when it generates code (patches/0003): before a function that other files have too, and
// for a template function that so far nobody needed the body of.
static bool emitted_elsewhere(llvm::StringRef name) {
  if (changes.on && changes.old.has(name)) return true;
  if (!name.starts_with("_Z")) return false; // see read_symbols
  if (!changes.on) return !g.claims.take(Claims::key(name), g.unit, true, g.file);
  auto *o = g.claims.find(Claims::key(name), false);
  unsigned owner = o ? Claims::file(*o) : 0;
  return owner && owner != unsigned(g.file) + 1;
}

static void instantiate_now(FunctionDecl *F) {
  Sema &S = g.ci->getSema();
  S.TUScope = g.scope; // cleared at the end of the file, but built-in functions are still declared in it
  S.InstantiateFunctionDefinition(F->getPointOfInstantiation(), F, /*Recursive=*/true, /*DefinitionRequired=*/false, /*AtEndOfTU=*/true);
  S.DefineUsedVTables();
  S.PerformPendingInstantiations(/*LocalOnly=*/false, /*AtEndOfTU=*/true);
}

// The same for an inline function of a shared header, of which the layer has kept only the text (patches/0004).
static void parse_now(FunctionDecl *F) {
  Sema &S = g.ci->getSema();
  S.TUScope = g.scope;
  auto it = S.LateParsedTemplateMap.find(F);
  if (it == S.LateParsedTemplateMap.end()) return;
  S.LateTemplateParser(S.OpaqueParser, *it->second);
  S.DefineUsedVTables();
  S.PerformPendingInstantiations(/*LocalOnly=*/false, /*AtEndOfTU=*/true);
}

// Machine code for one module: TPDE first, LLVM for what TPDE hands back and for debug information.
static bool emit(llvm::Module &M, const string &path) {
  using namespace llvm;
  std::string err;
  const Target *T = TargetRegistry::lookupTarget(M.getTargetTriple(), err);
  if (!T) return false;
  std::unique_ptr<TargetMachine> TM(T->createTargetMachine(M.getTargetTriple(), g.ci->getTargetOpts().CPU,
                                                           join(g.ci->getTargetOpts().Features, ","), llvm::TargetOptions(),
                                                           Reloc::PIC_, std::nullopt, CodeGenOptLevel::None));
  if (!g.windows) { // TPDE needs these passes first, and emitBackendOutput runs its own
    LoopAnalysisManager LAM;
    FunctionAnalysisManager FAM;
    CGSCCAnalysisManager CGAM;
    ModuleAnalysisManager MAM;
    PassBuilder PB(TM.get());
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
    PB.buildO0DefaultPipeline(OptimizationLevel::O0).run(M, MAM);
  }
  vector<uint8_t> buf;
  static const bool comparable = getenv("CWK_COMPARABLE"); // the same back end for all, to compare builds
  const bool debug = g.ci->getCodeGenOpts().getDebugInfo() != llvm::codegenoptions::NoDebugInfo; // TPDE writes none
  if (auto C = tpde_llvm::LLVMCompiler::create(M.getTargetTriple()); !comparable && !debug && !g.windows && C && C->compile_to_elf(M, buf))
    return write_file(path, reinterpret_cast<char *>(buf.data()), buf.size());
  // The way of Clang itself, so that every code generation option is the one Clang would use.
  auto OS = std::make_unique<raw_fd_ostream>(path, *new std::error_code);
  if (OS->has_error()) return false;
  // EmitLLVMOnlyAction already ran GCOVProfiler. Running it again when lowering
  // the module registers a second writer and counts every execution twice.
  g.ci->getCodeGenOpts().CoverageNotesFile.clear();
  g.ci->getCodeGenOpts().CoverageDataFile.clear();
  emitBackendOutput(*g.ci, g.ci->getCodeGenOpts(), g.ci->getTarget().getDataLayoutString(), &M, Backend_EmitObj,
                    g.ci->getVirtualFileSystemPtr(), std::move(OS));
  return !g.ci->getDiagnostics().hasErrorOccurred();
}

// Functions that become part of their callers even without optimization, so that a change of one has to reach those. Clang
// inlines them before the module gets here, so this looks before its first pass.
static std::set<string> inlined_names;
struct FindInlined : llvm::PassInfoMixin<FindInlined> {
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &) {
    using namespace llvm;
    for (auto &F : M) {
      if (F.isIntrinsic() || F.use_empty() || F.getName().starts_with("_mm")) continue;
      bool inside = F.hasFnAttribute(Attribute::AlwaysInline) || any_of(F.users(), [&](User *U) {
        auto *C = dyn_cast<CallBase>(U);
        return C && C->getCalledOperand() == &F && C->getAttributes().hasFnAttr(Attribute::AlwaysInline);
      });
      if (inside) inlined_names.insert(F.getName().str());
    }
    return PreservedAnalyses::all();
  }
  static bool isRequired() { return true; }
};
static void write_inlined(const string &path, bool add = false) {
  auto names = inlined_names;
  if (string old = add ? read_file(path) : ""; !old.empty())
    for (llvm::StringRef rest = old, l; !rest.empty();) std::tie(l, rest) = rest.split('\n'), names.insert(l.str());
  string text;
  for (auto &name : names) text += name + "\n";
  if (text.empty()) unlink(path.c_str());
  else write_file(path, text.data(), text.size());
}

// Writes the files that this one includes or uses. The server adds what those include.
static bool write_deps(SourceManager &SM) {
  UsedHeaders V(SM);
  // The declarations parsed for this file are already in memory. Loading the rest
  // can stall the AST reader on a PCH, only to skip those declarations below.
  for (Decl *D : g.ast->getTranslationUnitDecl()->noload_decls())
    if (D->getLocation().isValid() && !(SM.getFileID(SM.getExpansionLoc(D->getLocation())) < g.first)) V.TraverseDecl(D);
  for (FileID F : g.used)
    if (auto E = SM.getFileEntryRefForID(F)) g.included.insert(path_of(E->getFileEntry()));
  string text;
  for (auto &p : g.included)
    if (!p.empty()) text += p + "\n";
  return write_file(output(g.unit, ".d"), text.data(), text.size());
}

// ---------------------------------------------------------------------------------------------
// Layers

// Records who includes whom in the shared headers.
struct IncludeRecorder : PPCallbacks {
  SourceManager &SM;
  IncludeRecorder(SourceManager &SM) : SM(SM) {}
  // CWK_HEADER_TIMES: writes the time that each header takes without those it includes, to objdir/header-times.
  const bool timed = getenv("CWK_HEADER_TIMES");
  double last = now();
  string current;
  std::map<string, double> times;
  void charge(const string &next) {
    double t = now();
    times[current] += t - last;
    last = t, current = next;
  }
  void FileChanged(SourceLocation Loc, FileChangeReason Reason, SrcMgr::CharacteristicKind, FileID) override {
    if (!timed || g.file >= 0 || (Reason != EnterFile && Reason != ExitFile)) return;
    auto E = SM.getFileEntryRefForID(SM.getFileID(SM.getExpansionLoc(Loc)));
    charge(E ? path_of(E->getFileEntry()) : "-");
  }
  void write_times() {
    if (!timed) return;
    charge("templates");
    std::ofstream out(g.objdir + "/header-times", g.layer ? std::ios::app : std::ios::trunc);
    for (auto &[path, t] : times) out << g.layer << "\t" << t << "\t" << path << "\n";
    times.clear();
  }
  void InclusionDirective(SourceLocation Loc, const Token &, StringRef Name, bool Angled, CharSourceRange,
                          OptionalFileEntryRef F, StringRef, StringRef, const Module *, bool,
                          SrcMgr::CharacteristicKind) override {
    if (!F || g.file >= 0) return;
    FileID from = SM.getFileID(Loc);
    string to = path_of(F->getFileEntry());
    if (start_up::on && from != g.items_file) start_up::includes[start_up::path(SM, Loc)].insert(to);
    if (from == g.items_file) g.edges += "I\t" + (Angled ? "<" + Name.str() + ">" : "\"" + Name.str() + "\"") + "\t" + to + "\n";
    else if (auto E = SM.getFileEntryRefForID(from)) g.edges += "E\t" + path_of(E->getFileEntry()) + "\t" + to + "\n";
  }
};

static IncludeRecorder *include_recorder = nullptr;

// Compilers show their messages. A layer only finds out which of its items fails. The one that parses the
// function bodies has no items, and its messages go to objdir/layers.log.
struct Messages : TextDiagnosticPrinter {
  using TextDiagnosticPrinter::TextDiagnosticPrinter;
  void HandleDiagnostic(DiagnosticsEngine::Level Level, const Diagnostic &Info) override {
    if (changes.on && Level >= DiagnosticsEngine::Error) {
      bool inside = false;
      if (Info.hasSourceManager())
        if (auto [F, at] = Info.getSourceManager().getDecomposedExpansionLoc(Info.getLocation()); F == g.first)
          for (auto &f : changes.functions) inside |= at >= f.range.begin && at <= f.range.close;
      changes.other_errors |= !inside;
    }
    if (g.file >= 0 || g.in_bodies) return TextDiagnosticPrinter::HandleDiagnostic(Level, Info);
    DiagnosticConsumer::HandleDiagnostic(Level, Info);
    if (Level < DiagnosticsEngine::Error || g.bad_item >= 0 || !Info.hasSourceManager()) return;
    SourceManager &SM = Info.getSourceManager();
    SourceLocation L = SM.getExpansionLoc(Info.getLocation());
    while (L.isValid() && SM.getFileID(L) != g.items_file) L = SM.getIncludeLoc(SM.getFileID(L));
    if (L.isValid()) g.bad_item = SM.getSpellingLineNumber(L) - 1;
  }
};

static bool send(int fd, const void *data, size_t n) { return ::write(fd, data, n) == ssize_t(n); }
static bool receive(int fd, void *data, size_t n) {
  for (char *p = static_cast<char *>(data); n;) {
    ssize_t k = ::read(fd, p, n);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return false;
    p += k, n -= k;
  }
  return true;
}

// A layer that writes to memory it shares with the one before breaks large pages into small ones, and a
// fork copies an entry for each small page. Puts the memory back on large pages.
static void collapse_memory() {
  if (std::exchange(g.collapsed, true)) return;
  constexpr uintptr_t large = 2 << 20;
#ifndef MADV_COLLAPSE
  constexpr int MADV_COLLAPSE = 25; // since Linux 6.1
#endif
  double t = now();
  size_t size = 0;
  std::ifstream maps("/proc/self/maps");
  vector<std::pair<uintptr_t, uintptr_t>> parts;
  for (string line; std::getline(maps, line);) {
    unsigned long begin, end, inode = 0;
    char mode[5];
    if (sscanf(line.c_str(), "%lx-%lx %4s %*s %*s %lu", &begin, &end, mode, &inode) < 3 || mode[1] != 'w' || mode[3] != 'p' || inode) continue;
    begin = llvm::alignTo(begin, large), end = llvm::alignDown(end, large);
    if (begin < end) parts.push_back({begin, end});
  }
  for (auto [begin, end] : parts)
    for (uintptr_t p = begin; p < end; p += large) size += !madvise(reinterpret_cast<void *>(p), large, MADV_COLLAPSE);
  if (g.verbose) fprintf(stderr, "cwk: layer %d: %zu MB on large pages in %.3f s\n", g.layer, size * 2, now() - t);
}

// Forks a compiler for each file. Returns true in the compilers.
static bool compile(const vector<unsigned> &todo) {
  if (todo.size() > g.jobs) collapse_memory();
  fflush(nullptr);
  auto one = [&](unsigned i, unsigned worker) {
    g.times[i] = {now(), 0, g.layer};
    auto &running = g.shared->running[g.layer][worker];
    pid_t p = fork();
    if (p == 0) {
      start_process();
      g.unit = i, g.file = file_of(i);
      if (g.unit != g.file) share.on = true, share.unit = g.shared->units[i - g.files.size()];
      llvm::FoldingSetSparse = false;
      profile::start();
      int fd = open(output(i, ".log").c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644);
      dup2(fd, 1), dup2(fd, 2), close(fd);
      return true;
    }
    running = p;
    // The process id stays taken until wait_ok, so the server cannot stop a wrong process.
    siginfo_t info;
    while (waitid(P_PID, p, &info, WEXITED | WNOWAIT) < 0 && errno == EINTR) {}
    running = 0;
    rusage use{};
    if (!wait_ok(p, &use) && !g.shared->cancel && g.shared->state[i] != Whole) g.shared->state[i] = Failed;
    Times &t = g.times[i];
    t.end = now();
    t.user = use.ru_utime.tv_sec + use.ru_utime.tv_usec * 1e-6;
    t.kernel = use.ru_stime.tv_sec + use.ru_stime.tv_usec * 1e-6;
    t.faults = use.ru_minflt;
    return false;
  };
  if (todo.size() == 1) return one(todo[0], 0);
  // One worker for each thread. A worker forks its compilers one after the other, so that copying the
  // page tables happens in parallel too.
  vector<pid_t> workers;
  for (unsigned w = 0; w < std::min<size_t>(g.jobs, todo.size()); ++w) {
    pid_t p = fork();
    if (p == 0) {
      if (g.shared->background) setpriority(PRIO_PROCESS, 0, 10);
      for (;;) {
        while (sem_wait(&g.shared->slots)) {}
        unsigned k = g.shared->cancel ? todo.size() : g.shared->next[g.layer].fetch_add(1);
        if (k < todo.size() && one(todo[k], w)) return true;
        sem_post(&g.shared->slots);
        if (k >= todo.size()) _exit(0);
      }
    }
    workers.push_back(p);
  }
  for (pid_t p : workers) wait_ok(p);
  return false;
}

// CWK_TEMPLATE_TIMES: each compiler writes the time that each class template took it, without what is nested, to
// objdir/N.templates.
struct TemplateTimes : TemplateInstantiationCallback {
  struct Open { const Decl *D; bool cls; double began, inside; };
  vector<Open> open;
  std::map<const Decl *, double> times;
  void initialize(const Sema &) override {}
  void finalize(const Sema &) override {}
  void atTemplateBegin(const Sema &, const Sema::CodeSynthesisContext &C) override {
    bool cls = C.Kind == Sema::CodeSynthesisContext::TemplateInstantiation && isa_and_nonnull<ClassTemplateSpecializationDecl>(C.Entity);
    open.push_back({C.Entity, cls, now(), 0});
  }
  void atTemplateEnd(const Sema &, const Sema::CodeSynthesisContext &) override {
    if (open.empty()) return;
    Open o = open.back();
    open.pop_back();
    double all = now() - o.began;
    if (o.cls) times[o.D] += all - o.inside;
    if (!open.empty()) open.back().inside += o.cls ? all : o.inside;
  }
  void write() {
    std::error_code e;
    llvm::raw_fd_ostream out(object(g.file, ".templates"), e);
    PrintingPolicy policy(g.ci->getLangOpts());
    for (auto &[D, t] : times) {
      out << t << "\t";
      cast<ClassTemplateSpecializationDecl>(D)->getNameForDiagnostic(out, policy, true);
      out << "\n";
    }
  }
};
static TemplateTimes *template_times = nullptr;

// Functions that are used only by skipped ones would look unused.
static void ignore_unused() {
  auto &D = g.ci->getDiagnostics();
  for (const char *group : {"unused-function", "unused-member-function", "unneeded-internal-declaration", "unused-private-field",
                            "unused-const-variable", "undefined-internal", "undefined-inline"})
    D.setSeverityForGroup(diag::Flavor::WarningOrError, group, diag::Severity::Ignored);
}
// If the server asks for a part of the file, finds the places that changed.
static void find_changed_functions(SourceManager &SM) {
  if (g.shared->state[g.unit] != Asked) return;
  changes.text = SM.getBufferData(g.first);
  changes.base = read_file(object(g.file, ".text"));
  auto hunks = part::compare(changes.base, changes.text, g.ci->getLangOpts());
  if (!hunks) whole_file("a preprocessor line or a long comment");
  if (hunks->empty()) { // only comments
    g.shared->state[g.unit] = Same;
    _exit(0);
  }
  if (!changes.old.read(read_file(object(g.file)))) whole_file("the old object");
  changes.on = true, changes.hunks = *hunks, changes.found.resize(hunks->size());
  g.shared->state[g.unit] = Whole; // should this compiler crash
  ignore_unused();
}

// #pragma cwk step: the end of a layer. Returns in a process that has something to parse next.
struct StepHandler : PragmaHandler {
  StepHandler() : PragmaHandler("step") {}

  void HandlePragma(Preprocessor &PP, PragmaIntroducer, Token &Tok) override {
    if (g.file >= 0) return; // a compiler at the end of its file
    SourceLocation L = Tok.getLocation();
    ++g.layer;
    int fd = g.pipes[g.layer][1];
    finish(PP, fd);
    for (;;) {
      char command;
      if (!receive(fd, &command, 1)) _exit(0);
      if (command == 'X') { // extend: the next layer reads these items
        if (g.next_layer > 0) waitpid(g.next_layer, nullptr, 0); // the server ended it
        g.step_began = now();
        pid_t p = fork();
        if (p == 0) {
          prctl(PR_SET_PDEATHSIG, SIGKILL);
          start_process();
          profile::start();
          g.next_layer = -1, g.collapsed = false;
          auto text = llvm::MemoryBuffer::getFile(g.objdir + "/items");
          g.items_file = PP.getSourceManager().createFileID(std::move(*text), SrcMgr::C_User, 0, 0, L);
          return enter(PP, Tok, g.items_file, L);
        }
        g.next_layer = p;
        send(fd, &p, sizeof p);
      } else if (command == 'M') { // nothing more will load
        collapse_memory();
      } else { // compile
        unsigned n;
        if (!receive(fd, &n, sizeof n)) _exit(0);
        vector<unsigned> todo(n);
        if (!receive(fd, todo.data(), n * sizeof n)) _exit(0);
        if (compile(todo)) return open_file(PP, Tok, L);
        send(fd, "D", 1);
      }
    }
  }

  static void enter(Preprocessor &PP, Token &Tok, FileID ID, SourceLocation L) {
    if (Tok.isNot(tok::eod)) PP.DiscardUntilEndOfDirective();
    PP.EnterSourceFile(ID, nullptr, L);
  }

  // Tells the server how the layer went, and what it read.
  static void finish(Preprocessor &PP, int fd) {
    auto &Diags = PP.getDiagnostics();
    // CWK_STEP_TIMES: what a layer spends its time on, in objdir/layers.log.
    static const bool timed = getenv("CWK_STEP_TIMES");
    double t = now();
    auto step = [&](const char *what) {
      if (!timed) return;
      rusage u;
      getrusage(RUSAGE_SELF, &u);
      double next = now();
      fprintf(stderr, "layer %d: %s %.1f ms, so far %.1f ms of kernel time and %ld faults\n", g.layer, what, (next - std::exchange(t, next)) * 1e3,
              u.ru_stime.tv_sec * 1e3 + u.ru_stime.tv_usec * 1e-3, u.ru_minflt);
    };
    t = g.step_began, step("headers");
    if (!Diags.hasErrorOccurred()) finish_templates(g.ci->getSema());
    step("templates");
    if (Diags.hasErrorOccurred()) {
      send(fd, "F", 1), send(fd, &g.bad_item, sizeof g.bad_item);
      pause();
    }
    SourceManager &SM = PP.getSourceManager();
    for (auto it = SM.fileinfo_begin(); it != SM.fileinfo_end(); ++it)
      if (string p = path_of(it->first.getFileEntry()); !p.empty() && g.headers.insert(p).second) g.edges += "H\t" + p + "\n";
    step("files");
    for (auto &e : PP.getIdentifierTable()) g.names.insert(e.getValue());
    step("names");
    write_file(g.objdir + "/layer", g.edges.data(), g.edges.size());
    g.edges.clear();
    include_recorder->write_times();
    step("notes for the server");
    fflush(nullptr);
    send(fd, "R", 1);
  }

  static void open_file(Preprocessor &PP, Token &Tok, SourceLocation L) {
    auto F = PP.getFileManager().getFileRef(g.files[g.file].path);
    if (!F) {
      fprintf(stderr, "cwk: cannot read %s\n", g.files[g.file].path.c_str());
      llvm::consumeError(F.takeError());
      fflush(nullptr);
      _exit(1);
    }
    // Quoted includes look up the file that contains them in this table.
    PP.getHeaderSearchInfo().getFileInfo(*F);
    PP.markIncluded(*F);
    g.first = PP.getSourceManager().createFileID(*F, L, SrcMgr::C_User);
    if (share.on) share.size = PP.getSourceManager().getBufferData(g.first).size() + 1, ignore_unused();
    else find_changed_functions(PP.getSourceManager());
    DelayInlineBodies = false; // what the file defines itself, it mostly needs
    if (getenv("CWK_TEMPLATE_TIMES")) {
      auto times = std::make_unique<TemplateTimes>();
      template_times = times.get();
      g.ci->getSema().TemplateInstCallbacks.push_back(std::move(times));
    }
    g.ast = &g.ci->getASTContext();
    g.scope = g.ci->getSema().TUScope;
    PP.addPPCallbacks(std::make_unique<SharedHeaderGuard>(PP.getSourceManager()));
    enter(PP, Tok, g.first, L);
  }
};

// The linker names of a function.
static void add_names(CodeGenerator &G, FunctionDecl *F, llvm::StringMap<bool> &names) {
  auto add = [&](GlobalDecl D) { names[G.GetMangledName(D)] = false; };
  if (auto *C = dyn_cast<CXXConstructorDecl>(F)) {
    add({C, Ctor_Complete}), add({C, Ctor_Base});
  } else if (auto *D = dyn_cast<CXXDestructorDecl>(F)) {
    if (D->isVirtual()) add({D, Dtor_Deleting});
    add({D, Dtor_Complete}), add({D, Dtor_Base});
  } else {
    add(F);
  }
}

// Whether start-up or exit code deals with a variable.
static bool is_computed(const VarDecl *V) {
  return (V->hasInit() && !V->hasConstantInitialization()) || V->needsDestruction(V->getASTContext());
}

// For an object and for a base class, a constructor does the same unless there are virtual bases. Clang then
// generates one of the two, but not knowing the body it asks for the other one.
static void find_twin(CodeGenerator &G, llvm::StringRef name, llvm::StringMap<string> &twins) {
  auto *D = dyn_cast_or_null<CXXMethodDecl>(G.GetDeclForMangledName(name));
  if (!D || D->getParent()->getNumVBases()) return;
  if (auto *K = dyn_cast<CXXConstructorDecl>(D)) twins[name] = G.GetMangledName({K, Ctor_Base}).str();
  if (auto *K = dyn_cast<CXXDestructorDecl>(D); K && name == G.GetMangledName({K, Dtor_Complete})) twins[name] = G.GetMangledName({K, Dtor_Base}).str();
}

// The parser skips the bodies of functions that did not change.
struct ChangesConsumer : MultiplexConsumer {
  using MultiplexConsumer::MultiplexConsumer;
  CodeGenerator *generator = nullptr;

  // Whether a function belongs to this share of the file, or to all of them.
  static bool is_mine(FunctionDecl *F) {
    if (!F || F->isTemplated() || F->getParentFunctionOrMethod()) return true;
    auto [file, at] = g.ci->getSourceManager().getDecomposedExpansionLoc(F->getLocation());
    if (file != g.first) return true;
    if (F->isMultiVersion() || F->hasAttr<GNUInlineAttr>()) whole_file("an attribute");
    auto &chunk = g.shared->chunks[share.unit.split][size_t(at) * max_chunks / share.size];
    unsigned char owner = 0, me = share.unit.number + 1;
    return chunk.compare_exchange_strong(owner, me) || owner == me;
  }
  static bool parse_here(FunctionDecl *F) {
    bool mine = is_mine(F);
    if (!F || F->isTemplated() || F->getParentFunctionOrMethod()) return true;
    if (F->isInlined() || F->getLexicalDeclContext()->isRecord()) {
      // Every share that uses it can emit it. The others keep the text until then (patches/0004).
      DelayInlineBodies = !mine;
      return true;
    }
    if (mine && g.ci->getSourceManager().getDecomposedExpansionLoc(F->getLocation()).first == g.first) share.functions.push_back(F);
    return mine;
  }
  void HandleInlineFunctionDefinition(FunctionDecl *F) override {
    if (share.on) DelayInlineBodies = false;
    MultiplexConsumer::HandleInlineFunctionDefinition(F);
  }
  // The variables that start-up code sets, and assembler code, are up to the first share.
  bool forward(Decl *D) {
    if (isa<NamespaceDecl, LinkageSpecDecl, ExportDecl>(D)) {
      for (auto *d : cast<DeclContext>(D)->decls())
        if (!forward(d)) return false;
      return true;
    }
    if (auto *V = dyn_cast<VarDecl>(D); V && V->isThisDeclarationADefinition() && !isTemplateInstantiation(V->getTemplateSpecializationKind()) &&
                                        !V->isInline() && !V->getDeclContext()->isDependentContext() && !V->isInvalidDecl() && is_computed(V)) {
      if (V->getTLSKind() != VarDecl::TLS_None) whole_file("a variable of each thread");
      if (share.unit.number) return true;
      if (!V->isExternallyVisible()) V->addAttr(UsedAttr::CreateImplicit(V->getASTContext())); // the others may need it
    }
    if (isa<FileScopeAsmDecl>(D) && share.unit.number) return true;
    return MultiplexConsumer::HandleTopLevelDecl(DeclGroupRef(D));
  }

  // Whether the parser should skip the body. Finds out which functions the changes are in.
  bool shouldSkipFunctionBody(Decl *D) override {
    if (share.on) return !parse_here(D->getAsFunction());
    auto *F = changes.on ? D->getAsFunction() : nullptr;
    if (!F || F->isTemplated()) return false;
    SourceManager &SM = g.ci->getSourceManager();
    auto [file, at] = SM.getDecomposedExpansionLoc(F->getLocation());
    if (file != g.first) return false;
    for (auto &f : changes.functions)
      if (at >= f.range.begin && at <= f.range.close) return false; // in a class in a changed function
    auto &hunks = changes.hunks;
    if (std::none_of(hunks.begin(), hunks.end(), [&, at = at](auto &h) { return h.begin > at; })) return true;
    FunctionTypeLoc type = F->getFunctionTypeLoc();
    if (!type || type.getRParenLoc().isInvalid()) return true;
    auto [end_file, end] = SM.getDecomposedExpansionLoc(type.getRParenLoc());
    if (end_file != g.first) return true;
    const LangOptions &options = g.ci->getLangOpts();
    auto range = part::definition(changes.text, end + 1, options);
    if (!range) return true;
    bool changed = false;
    for (size_t i = 0; i < hunks.size(); ++i)
      if (range->begin < hunks[i].begin && hunks[i].end <= range->close) changes.found[i] = changed = true;
    if (!changed) return true;
    if (F->hasAttr<AlwaysInlineAttr>() || F->hasAttr<GNUInlineAttr>() || F->hasAttr<ConstructorAttr>() || F->hasAttr<DestructorAttr>() ||
        F->hasAttr<AliasAttr>() || F->hasAttr<IFuncAttr>() || F->hasAttr<AsmLabelAttr>() || F->isMultiVersion())
      whole_file("an attribute");
    // The function must have been there before, with the same beginning and end.
    auto before = part::definition(changes.base, part::old_offset(hunks, end + 1), options);
    if (!before || before->begin != part::old_offset(hunks, range->begin) || before->close != part::old_offset(hunks, range->close))
      whole_file("the function ends elsewhere");
    changes.functions.push_back({F, *range});
    return false;
  }
  void release(SourceLocation place) {
    if (start_up::on && g.file >= 0) start_up::release(g.ci->getSourceManager(), place, [&](Decl *d) { return MultiplexConsumer::HandleTopLevelDecl(DeclGroupRef(d)); });
  }
  // A layer cannot keep these back, as nothing says which files need them. So every file depends on the header behind each.
  void HandleCXXStaticMemberVarInstantiation(VarDecl *V) override {
    if (start_up::on && g.file < 0 && start_up::has_one(V))
      for (SourceLocation at : {V->getLocation(), V->getPointOfInstantiation()})
        if (at.isValid()) g.used.insert(g.ci->getSourceManager().getFileID(g.ci->getSourceManager().getExpansionLoc(at)));
    MultiplexConsumer::HandleCXXStaticMemberVarInstantiation(V);
  }
  bool HandleTopLevelDecl(DeclGroupRef D) override {
    if (start_up::on && g.file < 0 && std::any_of(D.begin(), D.end(), start_up::has_one))
      return std::all_of(D.begin(), D.end(), [&](Decl *d) {
        return start_up::keep(g.ci->getSourceManager(), d, [&](Decl *d) { return MultiplexConsumer::HandleTopLevelDecl(DeclGroupRef(d)); });
      });
    if (!D.isNull()) release((*D.begin())->getBeginLoc());
    if (share.on) {
      DelayInlineBodies = false;
      return std::all_of(D.begin(), D.end(), [&](Decl *d) { return forward(d); });
    }
    if (changes.on && !D.isNull()) {
      Decl *first = *D.begin();
      auto *F = dyn_cast<FunctionDecl>(first);
      auto *V = dyn_cast<VarDecl>(first);
      bool instance = (F && F->isTemplateInstantiation()) || (V && isTemplateInstantiation(V->getTemplateSpecializationKind()));
      if (!instance && g.ci->getSourceManager().getDecomposedExpansionLoc(first->getLocation()).first == g.first) return true;
    }
    return MultiplexConsumer::HandleTopLevelDecl(D);
  }
  void HandleTranslationUnit(ASTContext &C) override {
    release({});
    if (changes.on && !g.ci->getDiagnostics().hasErrorOccurred()) {
      if (std::find(changes.found.begin(), changes.found.end(), false) != changes.found.end()) whole_file("a change outside of functions");
      for (auto &f : changes.functions) {
        Stmt *body = f.decl->getBody();
        if (!body || g.ci->getSourceManager().getDecomposedExpansionLoc(body->getEndLoc()).second != f.range.close) whole_file("the body ends elsewhere");
        f.decl->addAttr(UsedAttr::CreateImplicit(C)); // so that it is generated even if nothing here uses it
        MultiplexConsumer::HandleTopLevelDecl(DeclGroupRef(f.decl));
      }
      for (auto &f : changes.functions) add_names(*generator, f.decl, changes.names);
    }
    if (share.on && !g.ci->getDiagnostics().hasErrorOccurred())
      for (auto *F : share.functions) {
        F->addAttr(UsedAttr::CreateImplicit(C));
        MultiplexConsumer::HandleTopLevelDecl(DeclGroupRef(F));
        add_names(*generator, F, share.names);
      }
    MultiplexConsumer::HandleTranslationUnit(C);
    if (g.ci->getDiagnostics().hasErrorOccurred() || !generator->GetModule()) return;
    if (changes.on)
      for (auto &F : *generator->GetModule())
        if (F.isDeclaration() && !F.use_empty() && !changes.old.has(F.getName())) find_twin(*generator, F.getName(), changes.twins);
    if (share.on) describe(*generator->GetModule());
  }

  // What part::Share has to know.
  void describe(llvm::Module &M) {
    for (auto &G : M.global_values()) {
      llvm::StringRef name = G.getName();
      if (name.empty() || name.starts_with("llvm.")) continue;
      auto *D = dyn_cast_or_null<ValueDecl>(generator->GetDeclForMangledName(name));
      if (!D) continue;
      auto *F = dyn_cast<FunctionDecl>(D);
      auto *V = dyn_cast<VarDecl>(D);
      if (G.isDeclaration()) {
        if (!D->isExternallyVisible()) share.hidden[name] = true;
        if (F && std::any_of(F->redecls_begin(), F->redecls_end(), [](auto *R) { return R->hasSkippedBody(); })) find_twin(*generator, name, share.twins);
      } else if (V && V->isFileVarDecl() && !V->isInline() && !isTemplateInstantiation(V->getTemplateSpecializationKind())) {
        if (auto *Def = V->getDefinition(); Def && is_computed(Def)) {
          share.computed[name] = true;
          // Clang leaves out such a variable if nothing uses it. Then the first share may not have it.
          if (share.unit.number && !D->getASTContext().DeclMustBeEmitted(Def)) whole_file("a variable that may be left out");
        }
      }
    }
  }
};

// Between two declarations the parser can go back to a stored function body.
struct BodiesHandler : PragmaHandler {
  BodiesHandler() : PragmaHandler("bodies") {}
  void HandlePragma(Preprocessor &, PragmaIntroducer, Token &) override { g.parse_bodies = g.file < 0; }
};
struct BodyParser : ASTConsumer {
  bool HandleTopLevelDecl(DeclGroupRef) override {
    if (!std::exchange(g.parse_bodies, false)) return true;
    Sema &S = g.ci->getSema();
    DelayInlineBodies = false, g.in_bodies = true;
    for (size_t i = 0; i < S.LateParsedTemplateMap.size(); ++i)
      if (auto &[F, text] = S.LateParsedTemplateMap.begin()[i]; F->isLateTemplateParsed()) S.LateTemplateParser(S.OpaqueParser, *text);
    S.LateParsedTemplateMap.clear();
    g.in_bodies = false;
    return true;
  }
};

struct Action : EmitLLVMOnlyAction {
  using EmitLLVMOnlyAction::EmitLLVMOnlyAction;
  std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &CI, StringRef File) override {
    vector<std::unique_ptr<ASTConsumer>> both;
    both.push_back(EmitLLVMOnlyAction::CreateASTConsumer(CI, File));
    if (g.store_bodies) both.push_back(std::make_unique<BodyParser>());
    auto consumer = std::make_unique<ChangesConsumer>(std::move(both));
    consumer->generator = getCodeGenerator();
    return consumer;
  }
  bool BeginSourceFileAction(CompilerInstance &CI) override {
    CI.getPreprocessor().AddPragmaHandler("cwk", new StepHandler);
    CI.getPreprocessor().AddPragmaHandler("cwk", new BodiesHandler);
    auto recorder = std::make_unique<IncludeRecorder>(CI.getSourceManager());
    include_recorder = recorder.get();
    CI.getPreprocessor().addPPCallbacks(std::move(recorder));
    return EmitLLVMOnlyAction::BeginSourceFileAction(CI);
  }
};

// Moves the code and constants of this program from its file to large pages in memory. The code of Clang is large
// and runs all over the place, so with small pages the processor often waits for addresses. Also, a
// forked process has to look up every small page of a file again, one page fault each.
static void use_large_pages_for_code() {
  // CWK_SMALL_PAGES is there to measure the difference. A profile needs the name of the file in the maps.
  if (getenv("CWK_SMALL_PAGES") || getenv("CWK_PROFILE")) return;
  constexpr uintptr_t large = 2 << 20;
  char self[PATH_MAX];
  ssize_t length = readlink("/proc/self/exe", self, sizeof self);
  if (length <= 0) return;
  vector<std::array<uintptr_t, 3>> parts; // begin, end, whether it is code
  std::ifstream maps("/proc/self/maps");
  for (string line; std::getline(maps, line);) {
    unsigned long begin, end;
    char mode[5];
    if (sscanf(line.c_str(), "%lx-%lx %4s", &begin, &end, mode) != 3 || mode[0] != 'r' || mode[1] == 'w') continue;
    if (!llvm::StringRef(line).ends_with(" " + string(self, length))) continue;
    begin = llvm::alignTo(begin, large), end = llvm::alignDown(end, large);
    if (begin < end) parts.push_back({begin, end, mode[2] == 'x'});
  }
  for (auto [begin, end, code] : parts) {
    size_t size = end - begin;
    void *room = mmap(nullptr, size + large, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (room == MAP_FAILED) continue;
    void *copy = reinterpret_cast<void *>(llvm::alignTo(reinterpret_cast<uintptr_t>(room), large));
    madvise(copy, size, MADV_HUGEPAGE);
    memcpy(copy, reinterpret_cast<void *>(begin), size);
    if (code) __builtin___clear_cache(static_cast<char *>(copy), static_cast<char *>(copy) + size); // nothing on x86
    if (mprotect(copy, size, PROT_READ | (code ? PROT_EXEC : 0))) continue;
    // One system call swaps the pages under the running code, which stays the same byte for byte.
    mremap(copy, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, reinterpret_cast<void *>(begin));
  }
}

// Installed builds keep the patched driver and resource headers next to cwk's
// bin directory. Resolve the path relative to the real binary, even via a symlink.
static const string &clang_driver() {
  static const string path = [] {
    std::filesystem::path driver(CWK_CLANG);
    if (driver.is_relative())
      driver = std::filesystem::read_symlink("/proc/self/exe").parent_path() / driver;
    return driver.lexically_normal().string();
  }();
  return path;
}

// The process that becomes layer 0. Every other layer and every compiler is a fork of it.
[[noreturn]] static void run_clang() {
  use_large_pages_for_code();
  profile::start();
  // Layers keep the large hash tables of Clang half as full as usual. A table that grows rewrites every node
  // in it, and in a compiler each rewritten page is a page to copy, so compilers should find room.
  llvm::FoldingSetSparse = true;
  // Clang leaves out an exception guard if it has already generated the called function and saw that it does
  // not throw. The object would then depend on the shared headers and on what other files emit.
  InferNoThrow = false;
  if (g.c) g.store_bodies = false; // C has no functions that several files define
  if (!g.c && !getenv("CWK_DUPLICATES")) EmittedElsewhere = emitted_elsewhere, InstantiateNow = instantiate_now;
  ParseNow = parse_now;
  DelayInlineBodies = g.store_bodies;
  string text;
  for (int i = 0; i <= max_layers; ++i) text += g.c ? "#pragma cwk step\nextern int cwk_step;\n" : "#pragma cwk step\n;\n";
  string main_file = g.objdir + (g.c ? "/cwk-main.c" : "/cwk-main.cc");
  write_file(main_file, text.data(), text.size());
  spdlog::set_level(spdlog::level::off); // TPDE reports what it hands back to LLVM
  // All that LLVM was built with, as --target may name another one.
  llvm::InitializeAllTargetInfos();
  llvm::InitializeAllTargets();
  llvm::InitializeAllTargetMCs();
  llvm::InitializeAllAsmPrinters();
  llvm::InitializeAllAsmParsers();

  vector<const char *> args = {clang_driver().c_str()};
  if (g.c) args.push_back("--driver-mode=gcc");
  for (auto &f : g.flags) args.push_back(f.c_str());
  args.push_back("-fsyntax-only");
  args.push_back(main_file.c_str());
  std::shared_ptr<CompilerInvocation> inv = createInvocation(args);
  if (!inv) _exit(1);
  inv->getFrontendOpts().DisableFree = true;
  inv->getFrontendOpts().SkipFunctionBodies = true; // ChangesConsumer has the last word
  inv->getCodeGenOpts().DisableFree = true;
  inv->getCodeGenOpts().ClearASTBeforeBackend = false;
  CompilerInstance CI(inv);
  g.ci = &CI;
  CI.getCodeGenOpts().PassBuilderCallbacks.push_back([](llvm::PassBuilder &PB) {
    PB.registerPipelineStartEPCallback([](llvm::ModulePassManager &MPM, llvm::OptimizationLevel) { MPM.addPass(FindInlined()); });
  });
  CI.createVirtualFileSystem();
  CI.createDiagnostics(new Messages(llvm::errs(), CI.getDiagnosticOpts()));
  // Clang maps large files into memory. An edit would change the text under a process that has read it, and with it
  // the numbers and strings in function bodies that are not parsed yet. "Volatile" files are copied instead.
  CI.createFileManager();
  CI.setSourceManager(new SourceManager(CI.getDiagnostics(), CI.getFileManager(), /*UserFilesAreVolatile=*/true));
  llvm::LLVMContext Ctx;
  Action act(&Ctx);
  bool ok = CI.ExecuteAction(act) && !CI.getDiagnostics().hasErrorOccurred();
  // Only compilers get here.
  if (template_times) template_times->write();
  if (g.file < 0) _exit(1);
  if (changes.on) {
    if (!ok && !changes.other_errors) g.shared->state[g.unit] = Failed, fflush(nullptr), _exit(1);
    std::unique_ptr<llvm::Module> M = act.takeModule();
    if (!ok || !M) whole_file("an error elsewhere");
    write_inlined(object(g.file, ".in"), true);
    part::Fit fit{*M, changes.old, std::to_string(g.file), changes.names, changes.twins};
    if (!fit.run()) whole_file(fit.why);
    string &old = changes.old.write();
    ok = write_file(object(g.file, ".old.o"), old.data(), old.size()) && emit(*M, object(g.file, ".part.o"));
    if (ok) g.shared->state[g.unit] = Done;
    fflush(nullptr);
    _exit(ok ? 0 : 1);
  }
  if (share.on) {
    if (!ok) fflush(nullptr), _exit(1);
    std::unique_ptr<llvm::Module> M = act.takeModule();
    if (!M) whole_file("no module");
    write_inlined(output(g.unit, ".in"));
    part::Share fit{*M, share.unit.number == 0, std::to_string(g.file), share.names, share.twins, share.hidden, share.computed};
    if (!fit.run()) whole_file(fit.why);
    ok = emit(*M, output(g.unit, ".o")) && write_deps(CI.getSourceManager());
    if (ok) g.shared->state[g.unit] = Done;
    fflush(nullptr);
    _exit(ok ? 0 : 1);
  }
  if (ok) {
    std::unique_ptr<llvm::Module> M = act.takeModule();
    string made = object(g.file, ".new"), path = object(g.file);
    if (M) write_inlined(object(g.file, ".in"));
    ok = M && emit(*M, made) && write_deps(CI.getSourceManager());
    M.release();
    string text = object(g.file, ".text"), new_text = text + ".new";
    auto &SM = CI.getSourceManager();
    llvm::StringRef used = SM.getBufferData(g.first);
    ok = ok && write_file(new_text, used.data(), used.size());
    if (ok && read_file(made) == read_file(path)) {
      unlink(made.c_str());
      ok = !rename(new_text.c_str(), text.c_str());
      if (ok) g.shared->state[g.unit] = Same;
    } else if (ok) {
      g.shared->state[g.unit] = Replacing;
      ok = !rename(new_text.c_str(), text.c_str()) && !rename(made.c_str(), path.c_str());
      if (ok) g.shared->state[g.unit] = Done;
    }
  }
  fflush(nullptr);
  _exit(ok ? 0 : 1);
}

// ---------------------------------------------------------------------------------------------
// The server: layers

static int open_pidfd(pid_t p) { return syscall(SYS_pidfd_open, p, 0); }

// Waits for an answer of a layer. Returns 0 if the layer ended instead.
static char answer(int i) {
  pollfd p[2] = {{g.pipes[i][0], POLLIN, 0}, {g.layers[i].pidfd, POLLIN, 0}};
  while (poll(p, 2, -1) < 0) {}
  char c = 0;
  if (p[0].revents & POLLIN) receive(g.pipes[i][0], &c, 1);
  return c;
}

static void drop_layers(int from) {
  for (int i = g.layers.size() - 1; i >= from; --i) {
    Layer &l = g.layers[i];
    kill(l.pid, SIGKILL);
    close(l.pidfd);
    for (auto &h : l.headers) g.graph.erase(h);
    char rubbish[256];
    while (recv(g.pipes[i][0], rubbish, sizeof rubbish, MSG_DONTWAIT) > 0) {}
    g.layers.pop_back();
  }
}

static void finish_compiling(int layer) {
  if (!std::exchange(g.layers[layer].compiling, false)) return;
  if (answer(layer) != 'D') fprintf(stderr, "cwk: a layer ended early\n"), _exit(1);
}

static bool loading() { return !g.layers.empty() && !g.layers.back().ready; }

// Starts to load the next group of headers.
static void load_next() {
  // A build only waits for the headers that many files share. After the answer, a layer parses the function
  // bodies that these headers have, so that a file that is edited does not have to. The other headers follow.
  while (!loading() && g.layers.size() < max_layers) {
    bool popular = !g.groups.empty() && g.groups.front().popular;
    if (!popular && !g.idle) break;
    bool bodies = !popular && g.store_bodies && g.layers.size() > 1 && std::none_of(g.layers.begin(), g.layers.end(), [](auto &l) { return l.bodies; });
    if (!bodies && g.groups.empty()) break;
    Layer l;
    string text;
    if (bodies) {
      l.bodies = true, text = "#pragma cwk bodies\n;\n";
      l.items = {"#pragma cwk bodies"}; // for the files that have to avoid it
    } else {
      auto group = g.groups.front();
      g.groups.erase(g.groups.begin());
      std::erase_if(group.items, [](auto &i) { return g.dropped.count(i); });
      if (group.items.empty()) continue;
      for (auto &i : group.items) text += "#include " + i + "\n";
      l.items = group.items, l.popular = group.popular;
    }
    text += ";\n";
    write_file(g.objdir + "/items", text.data(), text.size());
    int below = g.layers.size() - 1;
    if (g.layers[below].compiling) finish_compiling(below);
    l.began = clock_ns();
    send(g.pipes[below][0], "X", 1);
    if (!receive(g.pipes[below][0], &l.pid, sizeof l.pid)) return;
    l.pidfd = open_pidfd(l.pid);
    g.layers.push_back(l);
  }
}

// Takes the answer of the layer that is loading, and starts the next one.
static void loaded() {
  int i = g.layers.size() - 1;
  Layer &l = g.layers[i];
  char c = answer(i);
  auto again = [&](vector<string> items, bool popular) {
    drop_layers(i);
    if (!items.empty()) g.groups.insert(g.groups.begin(), {items, popular});
  };
  if (c != 'R') {
    int bad = -1;
    if (c == 'F') receive(g.pipes[i][0], &bad, sizeof bad);
    vector<string> items = l.items;
    if (l.bodies) { // a body has an error: the files that need it report it
      g.store_bodies = false;
      again({}, false);
      return load_next();
    }
    if (bad >= 0 && bad < int(items.size())) {
      if (g.verbose) fprintf(stderr, "cwk: not shared: %s\n", items[bad].c_str());
      g.dropped.insert(items[bad]);
      items.erase(items.begin() + bad);
      again(items, l.popular);
    } else { // unclear which one: do without the group
      if (g.verbose) fprintf(stderr, "cwk: a group of %zu headers is not shared\n", items.size());
      again({}, false);
    }
    return load_next();
  }
  std::ifstream info(g.objdir + "/layer");
  bool stale = false;
  for (string kind, a, b; std::getline(info, kind, '\t');) {
    if (kind == "H") {
      std::getline(info, a);
      l.headers.insert(a);
      Stamp s = stamp(a);
      auto [it, fresh] = g.stamps.emplace(a, s);
      if (!fresh && it->second != s) stale = true;    // the next look for changes deals with it
      if (s.time >= l.began) it->second = {}, stale = true;
      continue;
    }
    std::getline(info, a, '\t'), std::getline(info, b);
    if (kind == "I") g.item_path[a] = b;
    else g.graph[a].push_back(b);
  }
  (void)stale;
  l.ready = true;
  if (g.verbose) fprintf(stderr, "cwk: layer %d: %zu items, %zu files, %.3f s\n", i, l.items.size(), l.headers.size(), (clock_ns() - l.began) * 1e-9);
  if (l.bodies) send(g.pipes[i][0], "M", 1); // files start from here that cannot use the layers above
  load_next();
  if (!loading() && !g.layers.back().bodies) send(g.pipes[g.layers.size() - 1][0], "M", 1);
}

// The files that this one leads to.
static void closure(const string &path, Paths &all) {
  if (!all.insert(path).second) return;
  if (auto it = g.graph.find(path); it != g.graph.end())
    for (auto &to : it->second) closure(to, all);
}

// The files that include one of these, directly or not, and these.
static Paths leading_to(const Paths &changed) {
  std::unordered_map<string, vector<const string *>> users;
  for (auto &[from, tos] : g.graph)
    for (auto &to : tos) users[to].push_back(&from);
  Paths all = changed;
  vector<string> todo(changed.begin(), changed.end());
  while (!todo.empty()) {
    string p = todo.back();
    todo.pop_back();
    for (auto *u : users[p])
      if (all.insert(*u).second) todo.push_back(*u);
  }
  return all;
}

// Replaces the layers that read a changed header. What leads to it loads last from now on.
static void replace_layers(const Paths &changed) {
  size_t from = 0;
  auto hit = [&](const Layer &l) { return std::any_of(changed.begin(), changed.end(), [&](auto &c) { return l.headers.count(c); }); };
  while (from < g.layers.size() && !hit(g.layers[from])) ++from;
  if (from == g.layers.size()) return;
  Paths affected = leading_to(changed);
  vector<decltype(g.groups)::value_type> groups;
  vector<string> late;
  bool late_popular = false;
  for (size_t i = from; i < g.layers.size(); ++i) {
    if (g.layers[i].bodies) continue;
    vector<string> keep;
    for (auto &item : g.layers[i].items) {
      bool bad = affected.count(g.item_path[item]);
      (bad ? late : keep).push_back(item);
      if (bad) late_popular |= g.layers[i].popular;
    }
    if (!keep.empty()) groups.push_back({keep, g.layers[i].popular});
  }
  drop_layers(from);
  g.groups.insert(g.groups.begin(), groups.begin(), groups.end());
  if (!late.empty()) {
    // After the popular ones, if a popular one is among them.
    auto at = late_popular ? std::find_if(g.groups.begin(), g.groups.end(), [](auto &x) { return !x.popular; }) : g.groups.end();
    g.groups.insert(at, {late, late_popular});
  }
  ++g.generation;
}

// A layer that is still loading can have read a header before it changed. Nothing is known about its headers yet.
static void restart_loading(const Paths &changed) {
  if (!loading() || g.layers.back().bodies) return;
  auto elsewhere = [](const string &c) { // a source file that nobody includes, or a header of a layer below
    return std::any_of(g.layers.begin(), g.layers.end(), [&](auto &l) { return l.headers.count(c); }) ||
           (std::any_of(g.files.begin(), g.files.end(), [&](auto &f) { return f.path == c; }) && std::none_of(g.files.begin(), g.files.end(), [&](auto &f) { return f.path != c && f.deps.count(c); }));
  };
  if (std::all_of(changed.begin(), changed.end(), elsewhere)) return;
  const vector<string> items = g.layers.back().items;
  const bool popular = g.layers.back().popular;
  drop_layers(g.layers.size() - 1);
  g.groups.insert(g.groups.begin(), {items, popular});
}

// What a file includes outside of any #if, as #include arguments, in order.
static vector<string> includes_of(const string &path) {
  vector<string> all;
  string dir = path.substr(0, path.rfind('/') + 1), text = read_file(path);
  int depth = 0;
  for (llvm::StringRef rest = text, l; !rest.empty();) {
    std::tie(l, rest) = rest.split('\n');
    l = l.ltrim();
    if (!l.consume_front("#")) continue;
    l = l.ltrim();
    if (l.starts_with("if")) ++depth;
    else if (l.starts_with("endif")) --depth;
    if (depth || !l.consume_front("include")) continue;
    l = l.ltrim();
    if (l.empty() || (l[0] != '<' && l[0] != '"')) continue;
    size_t end = l.find(l[0] == '<' ? '>' : '"', 1);
    if (end == llvm::StringRef::npos) continue;
    string name = l.slice(1, end).str();
    llvm::StringRef ext = llvm::StringRef(name).rsplit('/').second;
    ext = (ext.empty() ? llvm::StringRef(name) : ext).rsplit('.').second;
    if (!(ext.empty() || ext == "h" || ext == "hh" || ext == "hpp" || ext == "hxx")) continue;
    string item = l[0] == '<' ? "<" + name + ">" : "\"" + name + "\"";
    if (l[0] == '"' && !access((dir + name).c_str(), R_OK)) {
      char *real = realpath((dir + name).c_str(), nullptr);
      item = "\"" + string(real ? real : dir + name) + "\"";
      free(real);
    }
    all.push_back(item);
  }
  return all;
}

// Puts headers in the order that lets the most work start early, and says after how much of all their text each one
// comes. A file can start when what it includes is there. The size of a header stands for the time that it takes.
static vector<std::pair<string, double>> order_headers(const std::set<string> &headers, const vector<vector<string>> &files) {
  struct Header {
    double size = 0;
    vector<int> all; // what it includes, directly or not, itself among them
    bool open = false, have = false;
  };
  vector<Header> known;
  std::unordered_map<string, int> ids;
  vector<string> dirs;
  for (size_t i = 0; i < g.flags.size(); ++i)
    for (llvm::StringRef option : {"-I", "-iquote", "-isystem"})
      if (llvm::StringRef f = g.flags[i]; f.consume_front(option)) dirs.push_back(f.empty() && i + 1 < g.flags.size() ? g.flags[i + 1] : f.str());
  auto look = [&](auto &self, const string &item) -> int { // a number for the header, or -1
    string name = item.substr(1, item.size() - 2), path = name[0] == '/' ? name : "";
    for (size_t i = 0; path.empty() && i < dirs.size(); ++i)
      if (string p = dirs[i] + "/" + name; !access(p.c_str(), R_OK)) path = p;
    if (path.empty()) return -1;
    auto [it, fresh] = ids.try_emplace(path, known.size());
    int id = it->second;
    if (!fresh) return id;
    known.emplace_back();
    known[id].size = 2000 + stamp(path).size, known[id].open = true;
    std::set<int> all = {id};
    for (auto &i : includes_of(path))
      if (int k = self(self, i); k >= 0 && !known[k].open) all.insert(known[k].all.begin(), known[k].all.end());
    known[id].all.assign(all.begin(), all.end()), known[id].open = false;
    return id;
  };
  struct Need {
    size_t file;
    vector<std::pair<string, int>> items;
    vector<int> all;
    double work;
  };
  vector<Need> left;
  for (size_t f = 0; f < files.size(); ++f) {
    Need n{f};
    std::set<int> all;
    for (auto &i : files[f]) {
      int id = look(look, i);
      if (headers.count(i)) n.items.push_back({i, id});
      if (id >= 0) all.insert(known[id].all.begin(), known[id].all.end());
    }
    n.all.assign(all.begin(), all.end());
    n.work = 5000 + std::max<int64_t>(0, stamp(g.files[f].path).size);
    left.push_back(n);
  }
  vector<Need> needs = left;
  vector<string> brought(known.size()); // by which shared header
  vector<std::pair<string, double>> order;
  std::set<string> taken;
  double sum = 0;
  while (!left.empty()) {
    auto missing = [&](const Need &n) {
      double size = 0;
      for (int h : n.all) size += known[h].have ? 0 : known[h].size;
      return size / n.work;
    };
    size_t best = 0;
    double least = 1e300;
    for (size_t i = 0; i < left.size(); ++i)
      if (double m = missing(left[i]); m < least) best = i, least = m;
    for (auto &[item, id] : left[best].items) {
      if (!taken.insert(item).second) continue;
      if (id >= 0)
        for (int h : known[id].all)
          if (!std::exchange(known[h].have, true)) sum += known[h].size, brought[h] = item;
      order.push_back({item, sum});
    }
    std::erase_if(left, [&](const Need &n) { return std::all_of(n.items.begin(), n.items.end(), [&](auto &i) { return taken.count(i.first); }); });
  }
  for (auto &o : order) o.second /= sum;
  for (auto &n : needs)
    for (int h : n.all)
      if (!brought[h].empty()) g.files[n.file].waits.insert(brought[h]);
  return order;
}

// Chooses the shared headers: what the files include outside of any #if, the most used ones first.
static void choose_headers() {
  std::unordered_map<string, int> at;
  vector<std::pair<string, int>> items; // in the order in which they first appear, as one may need what comes before it
  vector<vector<string>> includes;
  for (auto &f : g.files) {
    f.items.clear(), f.waits.clear();
    includes.push_back(includes_of(f.path));
    for (auto &item : includes.back()) {
      if (!f.items.insert(item).second) continue;
      auto [i, first] = at.try_emplace(item, items.size());
      if (first) items.push_back({item, 0});
      ++items[i->second].second;
    }
  }
  std::stable_sort(items.begin(), items.end(), [](auto &a, auto &b) {
    bool sa = a.first[0] == '<', sb = b.first[0] == '<';
    return sa != sb ? sa : a.second > b.second;
  });
  const int popular = std::max<int>(1, g.files.size() / 70); // from 5 to 32 of 351 files, the first build takes the same time
  const int steps = 3; // each costs time, and lets more files start before all headers are there
  vector<string> library, others;
  std::set<string> project;
  for (auto &[item, n] : items)
    if (n < popular) others.push_back(item);
    else if (item[0] == '<') library.push_back(item);
    else project.insert(item);
  if (!library.empty()) g.groups.push_back({library, true});
  vector<string> group;
  int step = 1;
  for (auto &[item, part] : order_headers(project, includes)) {
    group.push_back(item);
    if (part * steps < step && part < 1) continue;
    step = int(part * steps) + 1;
    g.groups.push_back({std::exchange(group, {}), true});
  }
  if (!group.empty()) g.groups.push_back({group, true});
  for (size_t i = 0, size = std::max<size_t>(8, (others.size() + 2) / 3); i < others.size(); i += size)
    g.groups.push_back({{others.begin() + i, others.begin() + std::min(others.size(), i + size)}, false});
}

// ---------------------------------------------------------------------------------------------
// The server: builds

// How many compilers should share a file, if there are `spare` threads that would have nothing to do. With enough files
// for all threads, shares only add work: a build from nothing takes 3.4 s instead of 3.0 s.
static unsigned shares_of(unsigned i, unsigned spare) {
  static const char *each = getenv("CWK_SHARES"); // so many for every file
  static const bool never = [] {
    if (g.c || g.windows || getenv("CWK_WHOLE") || (getenv("CWK_COMPARABLE") && !each)) return true; // part.h changes ELF objects of C++
    return std::any_of(g.flags.begin(), g.flags.end(), [](llvm::StringRef f) { return f.starts_with("-fprofile") || f.starts_with("-fcoverage") || f == "--coverage" || f.starts_with("-fsanitize"); });
  }();
  const File &f = g.files[i];
  if (never || !f.divisible || g.undivided.count(i)) return 1;
  constexpr int64_t size = 16 << 10;
  if (each) return std::clamp<unsigned>(atoi(each), 1, max_shares);
  return std::clamp<int64_t>((g.stamps[f.path].size + size / 2) / size, 1, std::min(max_shares, spare + 1));
}
static int64_t weight(unsigned unit) {
  const File &f = g.files[file_of(unit)];
  return g.stamps[f.path].size / (unit < g.files.size() ? 1 : f.shares);
}
// Replaces large files by units. The ones that take the longest come first, so that none of them starts at the end.
static void divide(vector<unsigned> &todo, unsigned &spare, const std::set<unsigned> &parts = {}) {
  vector<unsigned> all;
  auto heavier = [](unsigned a, unsigned b) { return weight(a) > weight(b); };
  std::stable_sort(todo.begin(), todo.end(), heavier);
  for (unsigned i : todo) {
    unsigned n = i < g.files.size() && !parts.count(i) ? shares_of(i, spare) : 1;
    if (n < 2 || g.units + n > max_units || g.splits == max_splits) {
      all.push_back(i);
      continue;
    }
    spare -= std::min(spare, n - 1);
    g.files[i].shares = n, g.files[i].first_unit = g.files.size() + g.units;
    for (auto &c : g.shared->chunks[g.splits]) c = 0;
    for (unsigned k = 0; k < n; ++k) {
      g.shared->units[g.units] = {i, g.splits, static_cast<unsigned char>(k), static_cast<unsigned char>(n)};
      all.push_back(g.files.size() + g.units++);
      g.shared->state[all.back()] = Unknown;
    }
    ++g.splits;
  }
  std::stable_sort(all.begin(), all.end(), heavier);
  todo = all;
}
// Takes the units out of what was compiled, and adds the files of which every share is there. What a unit has claimed
// belongs to its file from now on. Returns those files.
static std::set<unsigned> unite(std::map<int, vector<unsigned>> &by_layer) {
  std::map<unsigned, int> files;
  for (auto &[layer, some] : by_layer)
    std::erase_if(some, [&, layer = layer](unsigned u) {
      if (u < g.files.size()) return false;
      auto &l = files[file_of(u)];
      l = std::max(l, layer);
      return true;
    });
  std::set<unsigned> done;
  for (auto [i, layer] : files) {
    bool all = true, bad = false, whole = false;
    for (unsigned k = 0; k < g.files[i].shares; ++k) {
      char s = g.shared->state[g.files[i].first_unit + k];
      all &= s != Unknown, bad |= s != Done, whole |= s == Whole;
    }
    if (!all) continue; // others follow
    if (whole) g.files[i].divisible = false;
    if (bad) g.undivided.insert(i);
    g.shared->state[i] = bad ? Whole : Done;
    by_layer[layer].push_back(i), done.insert(i);
  }
  if (!files.empty())
    for (size_t k = 0; k < g.claims.slots; ++k)
      if (unsigned o = Claims::file(g.claims.owners[k]); o > g.files.size()) g.claims.give(g.claims.owners[k], file_of(o - 1) + 1);
  return done;
}
// What a compiler reported, without the line that says that the file was included from the main file of cwk.
static string log_of(const string &path) {
  string text = read_file(path), all;
  for (llvm::StringRef rest = text, l; !rest.empty();) {
    std::tie(l, rest) = rest.split('\n');
    if (!l.contains("In file included from ") || !l.contains("/cwk-main.c")) all += l.str() + "\n";
  }
  return all;
}

// The messages of all shares. What is not in a function they all report.
static string messages(unsigned i, bool shares) {
  if (!shares) return log_of(object(i, ".log"));
  string all;
  std::set<string> seen;
  for (unsigned k = 0; k < g.files[i].shares; ++k) {
    string text = log_of(output(g.files[i].first_unit + k, ".log")), block;
    auto end = [&] {
      if (!block.empty() && seen.insert(block).second) all += block;
      block.clear();
    };
    for (llvm::StringRef rest = text, l; !rest.empty();) {
      std::tie(l, rest) = rest.split('\n');
      if (l.contains(": warning: ") || l.contains(": error: ") || l.starts_with("In file included")) end();
      block += l.str() + "\n";
    }
    end();
  }
  return all;
}

// Sends files to a layer to compile, and waits.
using Work = vector<std::pair<int, vector<unsigned>>>; // layer, files
static void start_compiling(const Work &work, bool background, const std::set<unsigned> &parts = {}) {
  g.shared->background = background, g.shared->cancel = false;
  for (auto &[layer, todo] : work) {
    if (todo.empty()) continue;
    g.shared->next[layer] = 0;
    for (unsigned i : todo) g.shared->state[i] = parts.count(i) ? Asked : Unknown;
    unsigned n = todo.size();
    g.layers[layer].compiling = true;
    send(g.pipes[layer][0], "C", 1), send(g.pipes[layer][0], &n, sizeof n), send(g.pipes[layer][0], todo.data(), n * sizeof n);
  }
}
static void compile_from(const Work &work, const std::set<unsigned> &parts) {
  start_compiling(work, false, parts);
  for (auto &[layer, todo] : work)
    if (!todo.empty()) finish_compiling(layer);
}

// The last ready layer without a header that the file avoids.
static int layer_for(const File &f) {
  int best = 0;
  for (int i = 1; i < int(g.layers.size()) && g.layers[i].ready; ++i) {
    auto &items = g.layers[i].items;
    if (!f.avoid.empty() && std::any_of(items.begin(), items.end(), [&](auto &x) { return f.avoid.count(x); })) break;
    best = i;
  }
  // Headers that few files share are of no use to the others, and can be in their way.
  auto of_use = [&](const Layer &l) {
    return l.popular || l.bodies || std::any_of(l.items.begin(), l.items.end(), [&](auto &x) { return f.items.count(x); });
  };
  while (best > 0 && !of_use(g.layers[best])) --best;
  return best;
}

// A build of many files while headers still load. A file starts as soon as the shared headers that it includes
// are there. Returns the files by the layer they started from, and leaves the others in `rest`.
static std::map<int, vector<unsigned>> compile_while_loading(vector<unsigned> &rest) {
  std::map<int, vector<unsigned>> started;
  int current = -1;
  // The thread that loads headers is what everything waits for, so it should not share its core.
  const unsigned most = g.jobs / 2; // more slow down the reading of the headers
  const int from = 1;
  for (unsigned k = most; k < g.jobs; ++k) sem_wait(&g.shared->slots);
  load_next();
  for (;;) {
    bool last = !loading() || !g.layers.back().popular;
    int layer = g.layers.size() - 1 - loading();
    if (last)
      for (unsigned k = most; k < g.jobs; ++k) sem_post(&g.shared->slots);
    if (layer > current && (last || layer >= from)) {
      if (auto it = started.find(current); it != started.end()) { // take back what has not started yet
        auto &files = it->second;
        unsigned n = std::min<unsigned>(files.size(), g.shared->next[current].exchange(files.size()));
        rest.insert(rest.end(), files.begin() + n, files.end());
        files.resize(n);
      }
      current = layer;
      Paths coming;
      if (!last) coming.insert(g.layers.back().items.begin(), g.layers.back().items.end());
      for (auto &group : g.groups)
        if (group.popular && !last) coming.insert(group.items.begin(), group.items.end());
      std::map<int, vector<unsigned>> work;
      vector<unsigned> later;
      for (unsigned i : rest) {
        const File &f = g.files[file_of(i)];
        auto comes = [&](auto &x) { return coming.count(x); };
        bool fits = f.avoid.empty() && std::none_of(f.items.begin(), f.items.end(), comes) && std::none_of(f.waits.begin(), f.waits.end(), comes);
        int l = last ? layer_for(f) : fits ? layer : -1;
        (l < 0 || started.count(l) ? later : work[l]).push_back(i);
      }
      unsigned spare = 0;
      for (auto &w : work) divide(w.second, spare);
      rest = later;
      start_compiling({work.begin(), work.end()}, false);
      started.insert(work.begin(), work.end());
    }
    if (last) break;
    loaded();
  }
  for (auto &w : started) finish_compiling(w.first);
  return started;
}

static bool any_unconfirmed() {
  return std::any_of(g.files.begin(), g.files.end(), [](auto &f) { return f.built == Unconfirmed && !f.part; });
}

static bool any_part() {
  return std::any_of(g.files.begin(), g.files.end(), [](auto &f) { return f.part == File::Made || f.part == File::Shares; });
}

// The C files of a C++ program. Their headers mean something else in C, so nothing is shared with the C++ files.
static string c_objects() { return g.objdir + "/c/objects"; }

static pid_t start_c() {
  if (g.c_part.empty()) return -1;
  vector<string> cmd = g.c_part;
  if (g.verbose) cmd.insert(cmd.begin() + 1, "-v");
  return run(cmd);
}

static bool finish_c(pid_t &p) {
  if (p < 0) return true;
  bool ok = wait_ok(std::exchange(p, -1));
  if (!ok || stamp(c_objects()).time >= g.program.time) g.linked = false;
  return ok;
}

// The flags that choose what the program is for, which the link needs as well as the compilers.
static vector<string> target_flags() {
  vector<string> chosen;
  for (size_t i = 0; i < g.flags.size(); ++i) {
    llvm::StringRef f = g.flags[i];
    auto any = [&](auto... prefix) { return (f.starts_with(prefix) || ...); };
    if ((f == "-target" || f == "--sysroot" || f == "--gcc-toolchain" || f == "-B") && i + 1 < g.flags.size())
      chosen.push_back(g.flags[i]), chosen.push_back(g.flags[++i]);
    else if (any("--target=", "--sysroot=", "--gcc-toolchain=", "--gcc-install-dir=", "--gcc-triple=", "-B", "-m", "-static", "-stdlib=", "-rtlib=", "-unwindlib="))
      chosen.push_back(g.flags[i]);
  }
  return chosen;
}

static bool link_program() {
  // A copy of the program may be running, so the new one replaces the file instead of its content.
  string made = g.out + ".new";
  vector<string> cmd = {clang_driver(), g.windows ? "-fuse-ld=lld" : "-fuse-ld=mold", "-Qunused-arguments", "-pthread", "-o", made}; // mold writes ELF only
  for (auto &f : target_flags()) cmd.push_back(f);
  if (g.c) cmd.insert(cmd.begin() + 1, "--driver-mode=gcc");
  const size_t first = cmd.size();
  for (unsigned i = 0; i < g.files.size(); ++i)
    if (g.files[i].part == File::Made) cmd.push_back(object(i, ".old.o")), cmd.push_back(object(i, ".part.o"));
    else if (g.files[i].part == File::Shares) for (unsigned k = 0; k < g.files[i].shares; ++k) cmd.push_back(object(i, share_ext(k, ".o").c_str()));
    else cmd.push_back(object(i));
  if (g.list_only) {
    string list;
    for (size_t k = first; k < cmd.size(); ++k) list += cmd[k] + "\n";
    return write_file(made, list.data(), list.size()) && !rename(made.c_str(), g.out.c_str());
  }
  if (!g.c_part.empty()) {
    std::ifstream list(c_objects());
    for (string l; std::getline(list, l);) cmd.push_back(l);
  }
  cmd.insert(cmd.end(), g.libraries.begin(), g.libraries.end());
  // If a program with parts of files does not link, whole files follow, and only their messages count.
  return wait_ok(run(cmd, any_part() ? g.objdir + "/link.log" : "")) && !rename(made.c_str(), g.out.c_str());
}

// The state on disk says what each object was made from, so that a new server compiles only what
// changed since the last one. It is absent while objects are being written.
static string state_file() { return g.objdir + "/state"; }

static void save_state() {
  std::unordered_map<string, unsigned> ids;
  string paths, files;
  for (auto &f : g.files) {
    files += "F " + std::to_string(f.built == Yes);
    for (auto &p : f.deps) {
      auto [it, fresh] = ids.try_emplace(p, ids.size());
      if (fresh) {
        Stamp &s = g.stamps[p];
        paths += "P " + std::to_string(s.time) + " " + std::to_string(s.size) + " " + std::to_string(s.text) + " " + p + "\n";
      }
      files += " " + std::to_string(it->second);
    }
    files += "\n";
    for (auto &item : f.avoid) files += "A " + item + "\n"; // belongs to the file above
  }
  string text = std::to_string(g.key) + "\n" + std::to_string(g.linked && !any_part()) + " " + std::to_string(g.program.time) + " " +
                std::to_string(g.program.size) + "\n" + paths + files;
  string temporary = state_file() + ".new";
  if (write_file(temporary, text.data(), text.size())) rename(temporary.c_str(), state_file().c_str());
  g.unsaved = false;
}

// A second name for each file of the last good build, outside of objdir. If objdir is deleted, the next server starts
// from there. It takes no room as long as objdir has the same files. CWK_CACHE says where, or "" for nowhere.
static string backup_folder() {
  const char *at = getenv("CWK_CACHE"), *cache = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
  if (at ? !*at : !cache && !home) return "";
  char name[20];
  snprintf(name, sizeof name, "/%016zx", size_t(g.key));
  return (at ? string(at) : cache ? cache + string("/cwk") : home + string("/.cache/cwk")) + name;
}

static bool same_file(const string &a, const string &b) {
  struct stat x, y;
  return !stat(a.c_str(), &x) && !stat(b.c_str(), &y) && x.st_ino == y.st_ino && x.st_dev == y.st_dev;
}
static bool put(const string &from, const string &to) {
  if (same_file(from, to)) return true;
  string made = to + ".new";
  unlink(made.c_str());
  if (link(from.c_str(), made.c_str())) {
    // Another file system: a copy, which has to look like the original.
    std::error_code e;
    std::filesystem::copy_file(from, made, e);
    struct stat st;
    if (e || stat(from.c_str(), &st)) return false;
    timespec times[2] = {st.st_atim, st.st_mtim};
    utimensat(AT_FDCWD, made.c_str(), times, 0);
  }
  return !rename(made.c_str(), to.c_str());
}

// From objdir to the backup, or back. The state goes last, as it says that the rest is there.
static bool copy_build(const string &from, const string &to, const string &program_from, const string &program_to) {
  std::error_code e;
  std::filesystem::create_directories(to, e);
  unlink((to + "/state").c_str());
  for (unsigned i = 0; i < g.files.size(); ++i)
    for (const char *kind : {".o", ".text"})
      if (string name = "/" + std::to_string(i) + kind; !put(from + name, to + name)) return false;
  return put(program_from, program_to) && put(from + "/state", to + "/state");
}

static void back_up() {
  string to = backup_folder();
  if (to.empty() || g.once || !g.linked || std::any_of(g.files.begin(), g.files.end(), [](auto &f) { return f.built != Yes; })) return;
  g.backed_up = copy_build(g.objdir, to, g.out, to + "/program");
  // Ten programs are enough.
  std::error_code e;
  vector<std::pair<int64_t, string>> all;
  for (auto &d : std::filesystem::directory_iterator(std::filesystem::path(to).parent_path(), e)) all.push_back({stamp(d.path().string() + "/state").time, d.path().string()});
  std::sort(all.rbegin(), all.rend());
  for (size_t i = 10; i < all.size(); ++i) std::filesystem::remove_all(all[i].second, e);
}

static void restore() {
  string from = backup_folder();
  if (from.empty() || g.once || !access(state_file().c_str(), F_OK) || access((from + "/state").c_str(), F_OK)) return;
  if (copy_build(from, g.objdir, from + "/program", g.out) && g.verbose) fprintf(stderr, "cwk: starts from the last build\n");
}

static void load_state() {
  std::ifstream in(state_file());
  string line;
  if (!std::getline(in, line) || line != std::to_string(g.key)) return;
  in >> g.linked >> g.program.time >> g.program.size;
  std::getline(in, line);
  vector<string> paths;
  size_t next = 0;
  while (std::getline(in, line)) {
    std::istringstream l(line.substr(2));
    if (line[0] == 'P') {
      Stamp s;
      string path;
      l >> s.time >> s.size >> s.text;
      l.get();
      std::getline(l, path);
      g.stamps[path] = s;
      paths.push_back(path);
    } else if (line[0] == 'A') {
      if (next) g.files[next - 1].avoid.insert(line.substr(2));
    } else if (next < g.files.size()) {
      File &f = g.files[next];
      bool built;
      l >> built;
      f.built = built ? Yes : No, f.base = built;
      for (size_t id; l >> id;) f.deps.insert(paths.at(id));
      if (access(object(next).c_str(), R_OK)) f.built = No;
      if (f.built) g.learn.push_back(next);
      ++next;
    }
  }
}

// Reads which functions and variables an object defines and uses, and brings the claims in line with it.
static void read_symbols(unsigned i) {
  if (g.objects.size() < g.files.size()) g.objects.resize(g.files.size());
  auto before = std::move(g.objects[i]);
  g.objects[i] = {};
  for (auto &name : before.defines) g.symbols[name].files.erase(i);
  for (auto &name : before.uses) g.symbols[name].users.erase(i);
  for (auto &name : before.inlined) g.inlined[name].files.erase(i);
  string inlined = read_file(object(i, ".in"));
  for (unsigned k = 0; k < g.files[i].shares && g.files[i].part == File::Shares; ++k) inlined += read_file(object(i, share_ext(k, ".in").c_str()));
  for (llvm::StringRef rest = inlined, name; !rest.empty();) {
    std::tie(name, rest) = rest.split('\n');
    if (name.empty() || (!name.starts_with("_Z") && !g.names_of.known(name))) continue;
    auto &x = g.inlined[name.str()];
    if (x.names.empty()) g.names_of.names_in(name, x.names);
    if (x.files.insert(i).second) g.objects[i].inlined.push_back(name.str());
  }
  auto finish = [&] {
    auto &shared = g.objects[i].shared;
    std::sort(shared.begin(), shared.end());
    for (auto &name : before.defines) {
      auto it = g.symbols.find(name);
      if (it == g.symbols.end()) continue;
      auto &y = it->second;
      if (auto *o = y.key ? g.claims.find(y.key, false) : nullptr; o && Claims::file(*o) == i + 1 && !std::binary_search(shared.begin(), shared.end(), y.key))
        g.claims.give(*o, y.files.empty() ? 0 : *y.files.begin() + 1);
      if (y.files.empty() && y.users.empty()) g.symbols.erase(it);
      else if (y.files.empty()) g.orphans.insert(name);
    }
    for (auto &name : before.uses)
      if (auto it = g.symbols.find(name); it != g.symbols.end() && it->second.files.empty()) {
        if (it->second.users.empty()) g.symbols.erase(it);
        else g.orphans.insert(name); // this file was perhaps to have it
      }
  };
  auto buffer = llvm::MemoryBuffer::getFile(object(i), false, false);
  if (!buffer || (*buffer)->getBufferSize() < sizeof(llvm::ELF::Elf64_Ehdr)) return finish();
  g.objects[i].size = (*buffer)->getBufferSize();
  // `shared`: a function of which the linker keeps one copy.
  auto add = [&](llvm::StringRef name, bool local, bool defined, bool shared) {
    // Nobody claims a function with a C name, so each file has a copy. It counts here if a header can have it.
    const bool c = !name.starts_with("_Z");
    if (c && (!defined || name.starts_with("__clang_") || !(shared || g.names_of.known(name)))) return;
    // A local symbol is no copy of one with the same name elsewhere.
    string key = local ? std::to_string(i) + " " + name.str() : name.str();
    auto &symbol = g.symbols[key];
    if (!defined) {
      symbol.users.insert(i), symbol.cannot.erase(i); // other code may have it
      g.objects[i].uses.push_back(key);
      if (symbol.files.empty()) g.orphans.insert(key);
      return;
    }
    if (symbol.names.empty()) g.names_of.names_in(name, symbol.names);
    symbol.files.insert(i);
    g.objects[i].defines.push_back(key);
    if (!shared || c) return;
    symbol.key = Claims::key(name);
    g.objects[i].shared.push_back(symbol.key);
    g.claims.take(symbol.key, i, false, i);
  };
  if (g.windows) {
    if (auto o = coff::open((*buffer)->getBuffer()))
      coff::each_symbol(*o, [&](const coff::Symbol &y) { add(y.name, y.local, y.defined, y.shared); });
    return finish();
  }
  using namespace llvm::ELF;
  const char *data = (*buffer)->getBufferStart();
  auto *head = reinterpret_cast<const Elf64_Ehdr *>(data);
  auto *sections = reinterpret_cast<const Elf64_Shdr *>(data + head->e_shoff);
  for (unsigned n = 0; n < head->e_shnum; ++n) {
    if (sections[n].sh_type != SHT_SYMTAB) continue;
    const char *names = data + sections[sections[n].sh_link].sh_offset;
    auto *symbols = reinterpret_cast<const Elf64_Sym *>(data + sections[n].sh_offset);
    for (size_t k = 0; k < sections[n].sh_size / sizeof(Elf64_Sym); ++k) {
      const Elf64_Sym &y = symbols[k];
      add(names + y.st_name, y.getBinding() == STB_LOCAL, y.st_shndx != SHN_UNDEF, y.getBinding() == STB_WEAK && y.getType() == STT_FUNC);
    }
  }
  finish();
}

// A compiler that was stopped may have claimed functions that its object does not have.
static void drop_stale_claims() {
  if (!g.stale_claims || !g.symbols_known) return;
  g.stale_claims = false;
  for (size_t k = 0; k < g.claims.slots; ++k) {
    unsigned owner = Claims::file(g.claims.owners[k]);
    if (!owner) continue;
    auto &shared = g.objects[owner - 1].shared;
    if (!std::binary_search(shared.begin(), shared.end(), g.claims.keys[k].load())) g.claims.give(g.claims.owners[k], 0);
  }
}

// A file may no longer have a function that others only declare. Gives each such function to a file that
// uses it, and returns the files to compile for that.
static std::set<unsigned> lacking; // those files until they have compiled. They need a new object even if their text stays the same
static vector<unsigned> replace_missing() {
  vector<unsigned> chosen;
  for (auto &name : g.orphans) {
    auto it = g.symbols.find(name);
    if (it == g.symbols.end() || !it->second.files.empty()) continue;
    auto *owner = g.claims.find(Claims::key(name), false);
    if (!owner) continue; // it comes from a library
    auto &y = it->second;
    if (unsigned o = Claims::file(*owner); o && y.users.count(o - 1)) {
      if (g.files[o - 1].built == No) continue; // it compiles soon
      y.cannot.insert(o - 1); // it had its chance
    }
    int best = -1;
    auto cost = [&](unsigned i) { return std::find(chosen.begin(), chosen.end(), i) != chosen.end() ? 0 : g.objects[i].size; };
    for (unsigned i : y.users)
      if (!y.cannot.count(i) && (best < 0 || cost(i) < cost(best))) best = i;
    if (best < 0) continue; // the linker reports it
    if (cost(best)) chosen.push_back(best);
    g.claims.give(*owner, best + 1);
    if (g.verbose) fprintf(stderr, "cwk: %s now comes from %s\n", name.c_str(), g.files[best].path.c_str());
  }
  g.orphans.clear();
  for (unsigned i : chosen) g.files[i].built = No, lacking.insert(i);
  return chosen;
}

// Takes functions out of an object, so that the linker uses the copy in another one. The object itself is
// out of date and compiles again later.
static bool remove_from_object(unsigned i, const std::set<string> &names) {
  using namespace llvm::ELF;
  string data = read_file(object(i));
  auto replace = [&] {
    string made = object(i, ".new");
    return write_file(made, data.data(), data.size()) && !rename(made.c_str(), object(i).c_str());
  };
  if (g.windows) return coff::remove(data, names) && replace();
  if (data.size() < sizeof(Elf64_Ehdr)) return false;
  auto *head = reinterpret_cast<Elf64_Ehdr *>(data.data());
  auto *sections = reinterpret_cast<Elf64_Shdr *>(data.data() + head->e_shoff);
  for (unsigned n = 0; n < head->e_shnum; ++n) {
    if (sections[n].sh_type != SHT_SYMTAB) continue;
    auto *symbols = reinterpret_cast<Elf64_Sym *>(data.data() + sections[n].sh_offset);
    const char *text = data.data() + sections[sections[n].sh_link].sh_offset;
    auto gone = [&](const Elf64_Sym &y) { return y.getBinding() != STB_LOCAL && names.count(text + y.st_name); };
    // The linker keeps one section group of each name, so the group must go too.
    for (unsigned k = 0; k < head->e_shnum; ++k) {
      Elf64_Shdr &group = sections[k];
      if (group.sh_type != SHT_GROUP || group.sh_link != n || !gone(symbols[group.sh_info])) continue;
      auto *members = reinterpret_cast<Elf64_Word *>(data.data() + group.sh_offset);
      for (unsigned m = 1; m < group.sh_size / sizeof *members; ++m) sections[members[m]].sh_flags &= ~uint64_t(SHF_GROUP);
      group.sh_type = SHT_NULL;
    }
    for (unsigned k = 0; k < sections[n].sh_size / sizeof(Elf64_Sym); ++k) {
      Elf64_Sym &y = symbols[k];
      if (y.st_shndx == SHN_UNDEF || !gone(y)) continue;
      y.st_shndx = SHN_UNDEF, y.st_value = y.st_size = 0;
      y.setBindingAndType(STB_GLOBAL, STT_NOTYPE);
    }
  }
  return replace();
}

// Files that wait until after the answer still have old copies of the functions that changed. Has one file
// make a new copy of each, the cheapest one that can, and takes the old ones out.
static void refresh_functions(vector<unsigned> &todo) {
  for (auto &[name, i] : std::exchange(g.given, {})) {
    if (g.files[i].built == No) g.given[name] = i; // not compiled yet
    else if (auto it = g.symbols.find(name); it != g.symbols.end() && !it->second.files.count(i)) it->second.cannot.insert(i);
  }
  if (!any_unconfirmed()) return;
  std::map<unsigned, std::set<string>> old;
  auto cost = [](unsigned i) { return g.files[i].built == No ? 0 : g.objects[i].size; };
  for (auto &entry : g.symbols) {
    auto &y = entry.second;
    if (std::none_of(y.files.begin(), y.files.end(), [](unsigned i) { return g.files[i].built == Unconfirmed; })) continue;
    if (std::none_of(y.names.begin(), y.names.end(), [](auto id) { return g.reach.contains(id); })) continue;
    auto *owner = y.key ? g.claims.find(y.key, false) : nullptr;
    int best = -1;
    for (unsigned i : y.files) // one that is up to date, or the smallest
      if (best < 0 || g.files[i].built == Yes || (g.files[best].built != Yes && cost(i) < cost(best))) best = i;
    if (owner && *owner & Claims::common && g.files[best].built != Yes)
      for (unsigned i : y.users)
        if (!y.cannot.count(i) && cost(i) < cost(best)) best = i;
    if (owner) g.claims.give(*owner, best + 1);
    if (!y.files.count(best)) g.given[entry.first().str()] = best;
    for (unsigned i : y.files) // the linker keeps the first copy
      if (int(i) < best && g.files[i].built == Unconfirmed) old[i].insert(entry.first().str());
    if (g.files[best].built == No || (g.files[best].built == Yes && y.files.count(best))) continue;
    g.files[best].built = No;
    todo.push_back(best);
  }
  for (auto &[i, names] : old) {
    if (g.files[i].built != Unconfirmed) continue;
    g.linked = false;
    if (remove_from_object(i, names)) read_symbols(i), g.files[i].cut = true;
    else g.files[i].built = No, todo.push_back(i); // it cannot keep the old ones
  }
}

static uint64_t text_hash(const string &path) { return std::max<uint64_t>(1, llvm::xxh3_64bits(read_file(path))); }

static vector<unsigned> find_changes() {
  Paths changed, blunt; // blunt: headers whose change may reach every file that depends on them
  for (auto &[path, old] : g.stamps)
    if (Stamp s = stamp(path); s != old) {
      if (old.text && s.size == old.size) s.text = text_hash(path);
      if (!s.text || s.text != old.text) changed.insert(path); // else it was only written again
      old = s;
    }
  restart_loading(changed);
  if (!any_unconfirmed()) g.reach = {};
  NameIndex::Reach reach;
  for (auto &c : changed)
    if (g.exact || !g.names_of.change(c, read_file(c), reach)) blunt.insert(c);
  if (blunt.size() < changed.size() && !g.names_of.spread(reach)) {
    if (g.verbose) fprintf(stderr, "cwk: everyone: %s\n", g.names_of.why.c_str());
    blunt = changed;
  }
  if (g.verbose && !changed.empty() && blunt.size() < changed.size())
    fprintf(stderr, "cwk: dirty: %s\ncwk: touched: %s\n", g.names_of.describe(reach.dirty).c_str(), g.names_of.describe(reach.touched).c_str());
  g.reach.dirty.insert(reach.dirty.begin(), reach.dirty.end());
  g.reach.touched.insert(reach.touched.begin(), reach.touched.end());
  vector<unsigned> todo;
  unsigned later = 0;
  // With a change of a header, nothing is left of what the files had.
  bool header = std::any_of(changed.begin(), changed.end(), [](auto &c) {
    return std::none_of(g.files.begin(), g.files.end(), [&](auto &f) { return f.path == c; }) || std::any_of(g.files.begin(), g.files.end(), [&](auto &f) { return f.path != c && f.deps.count(c); });
  });
  for (unsigned i = 0; i < g.files.size(); ++i) {
    File &f = g.files[i];
    if (header) {
      if (std::any_of(changed.begin(), changed.end(), [&](auto &c) { return c != f.path && f.deps.count(c); })) f.base = false;
      if (std::exchange(f.part, File::None)) f.built = No, g.linked = false;
    }
    for (auto &c : changed) {
      if (f.built == No) break;
      if (c == f.path || (f.deps.count(c) && (blunt.count(c) || g.names_of.mentions(i, reach.dirty)))) f.built = No;
      else if (f.deps.count(c)) f.built = Unconfirmed;
    }
    if (f.built == Yes && g.backed_up && access(object(i).c_str(), F_OK))
      for (const char *kind : {".o", ".text"}) put(backup_folder() + "/" + std::to_string(i) + kind, object(i, kind));
    bool there = f.part == File::Shares || !access(object(i).c_str(), F_OK);
    for (unsigned k = 0; k < f.shares && f.part == File::Shares; ++k) there &= !access(object(i, share_ext(k, ".o").c_str()).c_str(), F_OK);
    if (f.built != No && !there) f.built = No, f.part = File::None, f.base = false, g.linked = false; // someone deleted it
    if (f.built == No) todo.push_back(i);
  }
  if (any_unconfirmed())
    for (auto &entry : g.inlined) {
      auto &x = entry.second;
      if (x.files.empty() || std::none_of(x.names.begin(), x.names.end(), [](auto id) { return g.reach.contains(id); })) continue;
      for (unsigned i : x.files)
        if (g.files[i].built == Unconfirmed) g.files[i].built = No, todo.push_back(i);
    }
  refresh_functions(todo);
  for (auto &f : g.files) later += f.built == Unconfirmed;
  if (g.verbose && later) fprintf(stderr, "cwk: %u files wait until after the answer\n", later);
  if (!changed.empty()) replace_layers(changed);
  return todo;
}

// Whether this header belongs to a C++ library other than the standard one, going by its folder.
static bool other_library(llvm::StringRef path) {
  if (!path.consume_front("/usr/include/") && !path.consume_front("/usr/local/include/")) return false;
  llvm::StringRef folder = path.split('/').first;
  return folder.size() != path.size() && folder != "c++" && folder != "linux" && folder != "asm-generic" && !folder.contains("-linux-gnu");
}

// Reads the names in headers and files that are new or changed. This happens after the answer.
static void learn_names() {
  if (g.exact || g.once) return;
  auto current = [](const string &p, string &text) { // the text that the last build saw
    text = read_file(p);
    return stamp(p) == g.stamps[p];
  };
  string text;
  Paths seen;
  for (unsigned i : g.learn) {
    File &f = g.files[i];
    if (f.built != Yes) continue;
    if (current(f.path, text)) g.names_of.set_file(i, text);
    for (auto &p : f.deps) {
      if (!seen.insert(p).second || p == f.path || g.names_of.knows(p) || g.library.count(p)) continue;
      llvm::StringRef ext = llvm::StringRef(p).rsplit('/').second.rsplit('.').second;
      bool library = llvm::StringRef(p).starts_with("/usr/") || p.find("/lib/clang/") != string::npos;
      if (library && g.library.insert(p).second && other_library(p)) g.names_of.add_library(read_file(p));
      if (library) continue;
      if ((ext == "h" || ext == "hh" || ext == "hpp" || ext == "hxx") && current(p, text)) g.names_of.set_header(p, text);
    }
  }
}

// Reads what the last build learned about dependencies. This happens after the answer.
static void learn_dependencies() {
  std::map<string, Paths> known;
  for (unsigned i : g.compiled) {
    File &f = g.files[i];
    if (f.built != Yes && f.part != File::Shares) continue;
    f.deps = {f.path};
    string text;
    if (f.part != File::Shares) text = read_file(object(i, ".d"));
    else for (unsigned k = 0; k < f.shares; ++k) text += read_file(object(i, share_ext(k, ".d").c_str()));
    std::istringstream in(text);
    for (string p; std::getline(in, p);) {
      auto [it, fresh] = known.try_emplace(p);
      if (fresh) closure(p, it->second);
      f.deps.insert(it->second.begin(), it->second.end());
    }
    for (auto &p : f.deps)
      if (!g.stamps.count(p)) {
        Stamp s = stamp(p);
        g.stamps[p] = s.time < g.began ? s : Stamp{}; // written during this build: look again next time
      }
  }
  g.learn.insert(g.learn.end(), g.compiled.begin(), g.compiled.end());
  g.compiled.clear();
  learn_names();
  for (unsigned i : g.learn)
    if (g.files[i].built == Yes) read_symbols(i);
  g.learn.clear();
  for (auto &[path, s] : g.stamps)
    if (!s.text && !g.once && stamp(path) == s) s.text = text_hash(path);
  g.symbols_known = std::none_of(g.files.begin(), g.files.end(), [](auto &f) { return f.built == No || f.part == File::Shares; });
  if (g.symbols_known) drop_stale_claims();
}

static void show_times(vector<unsigned> done, double since) {
  double sum = 0, user = 0, kernel = 0;
  long faults = 0;
  std::map<int, int> layers;
  for (unsigned i : done) {
    Times &t = g.times[i];
    sum += t.end - t.start, user += t.user, kernel += t.kernel, faults += t.faults, ++layers[t.layer];
  }
  if (getenv("CWK_HEADER_TIMES")) {
    std::ofstream out(g.objdir + "/file-times", std::ios::app);
    for (unsigned i : done)
      out << g.times[i].layer << "\t" << g.times[i].user << "\t" << g.times[i].kernel << "\t" << g.times[i].end - g.times[i].start << "\t" << g.files[file_of(i)].path << "\n";
  }
  fprintf(stderr, "cwk: round: %zu files, %.3f s, %.1f s in all processes (user %.1f, kernel %.1f, %ld faults), layers",
          done.size(), now() - since, sum, user, kernel, faults);
  for (auto [layer, n] : layers) fprintf(stderr, " %d:%d", layer, n);
  fprintf(stderr, "\n");
  std::sort(done.begin(), done.end(), [](unsigned a, unsigned b) { return g.times[a].end > g.times[b].end; });
  for (size_t k = 0; k < std::min<size_t>(4, done.size()); ++k) {
    Times &t = g.times[done[k]];
    fprintf(stderr, "cwk:   last: %.2f to %.2f, layer %d, %s\n", t.start - since, t.end - since, t.layer,
            g.files[file_of(done[k])].path.c_str());
  }
}

static int build() {
  g.idle = false;
  double t = now();
  int64_t began = clock_ns();
  pid_t c_files = start_c();
  vector<unsigned> todo = find_changes();
  note("look for changes", t);
  if (todo.empty() && !finish_c(c_files)) return 1;
  for (auto &l : g.libraries)
    if (l[0] != '-' && stamp(l).time > g.program.time) g.linked = false;
  if (todo.empty() && g.linked && stamp(g.out) == g.program) return 0;
  unlink(state_file().c_str());
  g.unsaved = true;
  g.units = g.splits = 0, g.undivided.clear();
  if (!todo.empty()) g.backed_up = false;
  // Largest files first, so that no long one starts at the end.
  std::stable_sort(todo.begin(), todo.end(),
                   [](unsigned a, unsigned b) { return g.stamps[g.files[a].path].size > g.stamps[g.files[b].path].size; });
  drop_stale_claims();
  vector<unsigned> rest = todo, unread = todo;
  if (g.symbols_known) // a background compiler that was stopped may have left some out
    for (unsigned i : replace_missing())
      if (std::find(rest.begin(), rest.end(), i) == rest.end()) rest.push_back(i), todo.push_back(i), unread.push_back(i);
  std::map<int, vector<unsigned>> first; // files that are compiled already, by layer
  if (todo.size() > g.jobs) {
    first = compile_while_loading(rest);
    note("headers and files", t);
  }

  double c = now();
  bool ok = true;
  auto add = [&](const vector<unsigned> &more) {
    for (unsigned i : more) {
      unread.push_back(i);
      if (std::find(todo.begin(), todo.end(), i) == todo.end()) todo.push_back(i);
    }
  };
  std::map<unsigned, Paths> avoided; // what each file avoided before this build
  // Files of which nothing but functions changed, perhaps.
  static const bool parts = !getenv("CWK_WHOLE") && !g.c && !g.windows; // part.h changes ELF objects of C++
  std::set<unsigned> trying;
  if (parts && !any_unconfirmed() && rest.size() <= 8)
    for (unsigned i : rest)
      if (!lacking.count(i) && g.files[i].base && layer_for(g.files[i]) > 0 && !access(object(i, ".text").c_str(), R_OK) && !access(object(i).c_str(), R_OK)) trying.insert(i);
  auto compile_rest = [&] {
    for (int round = 0; !rest.empty() || !first.empty(); ++round) {
      std::map<int, vector<unsigned>> by_layer = std::exchange(first, {});
      double r = by_layer.empty() ? now() : t;
      if (by_layer.empty()) {
        for (unsigned i : rest) {
          const File &f = g.files[file_of(i)];
          int layer = layer_for(f);
          // A single-source batch can acquire speculative layers while idle.
          // Keep them for patches, but after a rejected patch go straight to
          // the layer that compiled the full file, not an untried deeper one.
          if (g.files.size() == 1 && round && !trying.count(i) && f.proven == g.generation)
            layer = std::min(layer, f.proven_layer);
          by_layer[layer].push_back(i);
        }
        unsigned spare = g.jobs - std::min<size_t>(g.jobs, rest.size());
        rest.clear();
        for (auto &w : by_layer) divide(w.second, spare, trying);
        compile_from({by_layer.begin(), by_layer.end()}, trying);
      }
      if (g.verbose) {
        vector<unsigned> done;
        for (auto &w : by_layer) done.insert(done.end(), w.second.begin(), w.second.end());
        show_times(done, r);
      }
      auto shared = unite(by_layer);
      vector<unsigned> again = rest;
      for (auto &[layer, some] : by_layer)
        for (unsigned i : some) {
          File &f = g.files[i];
          char s = g.shared->state[i];
          if (trying.count(i) && (s == Done || s == Same)) {
            if (s == Done || f.part == File::Made) g.linked = false;
            f.built = Unconfirmed, f.part = s == Done ? File::Made : File::Comments;
            f.proven = g.generation, f.proven_layer = layer;
          } else if (s == Whole) {
            trying.erase(i);
            if (g.verbose) fprintf(stderr, "cwk: again, the whole file: %s\n%s", f.path.c_str(), messages(i, shared.count(i)).c_str());
            again.push_back(i);
            continue;
          } else if (s == Done && shared.count(i)) {
            lacking.erase(i);
            f.built = Unconfirmed, f.part = File::Shares, f.base = false, g.linked = false;
            f.proven = g.generation, f.proven_layer = layer;
          } else if (s == Done || s == Same) {
            lacking.erase(i);
            f.built = Yes, f.proven = g.generation, f.proven_layer = layer, f.base = true;
            if (s == Done || f.part) g.linked = false;
            f.part = File::None;
          } else if (layer > 0 && (s == Unsafe || f.proven != g.generation || layer > f.proven_layer)) {
            // Perhaps the shared headers are to blame. A file that did compile with them has an error of
            // its own, and the answer should be quick.
            // Step back to the layer that it did compile with, else one layer, else to none.
            avoided.try_emplace(i, f.avoid);
            int back = f.proven == g.generation && f.proven_layer < layer ? f.proven_layer + 1 : round ? 1 : layer;
            for (int l = back; l <= layer; ++l) f.avoid.insert(g.layers[l].items.begin(), g.layers[l].items.end());
            again.push_back(i);
            if (g.verbose) fprintf(stderr, "cwk: again, with fewer shared headers: %s\n", f.path.c_str());
            continue;
          } else {
            ok = false;
            if (auto it = avoided.find(i); it != avoided.end()) f.avoid = it->second; // it was not to blame
          }
          if (string log = messages(i, shared.count(i)); !log.empty()) fwrite(log.data(), 1, log.size(), stderr);
        }
      rest = again;
      if (rest.empty() && ok && g.symbols_known) {
        // A new object may no longer have a function that others need.
        for (unsigned i : unread)
          if (!trying.count(i) && g.files[i].part != File::Shares) read_symbols(i);
        unread.clear();
        refresh_functions(rest);
        for (unsigned i : replace_missing()) {
          trying.erase(i);
          if (std::find(rest.begin(), rest.end(), i) == rest.end()) rest.push_back(i);
        }
        g.undivided.insert(rest.begin(), rest.end()); // only a whole object shows what it has
        add(rest);
        round = -1;
      }
    }
  };
  compile_rest();
  ok &= finish_c(c_files);
  note("compile", c);

  g.compiled = todo, g.began = began;
  if (g.verbose) fprintf(stderr, "cwk: %zu of %zu files compiled\n", todo.size(), g.files.size());
  if (!ok) return g.linked = false, g.stale_claims = true, fprintf(stderr, "cwk: build failed\n"), 1;
  if (g.linked && stamp(g.out) == g.program) return note("build", t), 0; // every object came out the same
  double l = now();
  g.linked = link_program();
  if (!g.linked && any_part()) {
    if (g.verbose) fprintf(stderr, "cwk: whole files, as the parts do not link\n%s", read_file(g.objdir + "/link.log").c_str());
    for (unsigned i = 0; i < g.files.size(); ++i)
      if (std::exchange(g.files[i].part, File::None)) g.files[i].built = No, rest.push_back(i), g.undivided.insert(i);
    trying.clear();
    add(rest), compile_rest(), g.compiled = todo, g.linked = ok && link_program();
  }
  bool again = !g.symbols_known;
  if (!g.linked) // no file has a function that several share, or one that could not have it has changed since
    for (auto &entry : g.symbols) {
      auto &y = entry.second;
      again |= !std::exchange(y.cannot, {}).empty() || (y.files.empty() && !y.users.empty() && g.claims.find(Claims::key(entry.first()), false));
    }
  if (!g.linked && again) {
    // Perhaps a file claimed a function and then failed. With all symbols known, another file can have it.
    for (unsigned i = 0; i < g.files.size(); ++i) read_symbols(i);
    g.symbols_known = g.stale_claims = true;
    drop_stale_claims();
    unread.clear();
    rest = replace_missing();
    for (unsigned i : rest) trying.erase(i);
    if (!rest.empty()) add(rest), compile_rest(), g.compiled = todo, g.linked = ok && link_program();
  }
  g.program = stamp(g.out);
  note("link", l);
  note("build", t);
  return g.linked ? 0 : 1;
}

// ---------------------------------------------------------------------------------------------
// The server: after the answer
//
// Files that a header change does not seem to reach compile now, with idle priority, so that the
// program always ends up as a full build would make it.

static void start_confirming() {
  std::map<int, vector<unsigned>> by_layer;
  for (unsigned i = 0; i < g.files.size(); ++i)
    if (g.files[i].built == Unconfirmed) by_layer[layer_for(g.files[i])].push_back(i);
  if (by_layer.empty()) return;
  g.confirming.assign(by_layer.begin(), by_layer.end());
  for (auto &w : by_layer) g.confirming_layers.insert(w.first);
  g.began = clock_ns(), g.backed_up = false;
  start_compiling(g.confirming, true);
}

static void end_confirming(bool link) {
  unsigned confirmed = 0, differ = 0, cut = 0;
  for (auto &[layer, files] : g.confirming)
    for (unsigned i : files) {
      File &f = g.files[i];
      char s = g.shared->state[i];
      if (s == Unknown) continue; // cancelled before its turn
      bool done = s == Done || s == Same;
      if (!done && layer > 0 && s != Replacing) { // perhaps the shared headers are to blame: step back a layer
        f.avoid.insert(g.layers[layer].items.begin(), g.layers[layer].items.end());
        continue;
      }
      if (done) lacking.erase(i);
      f.built = done ? Yes : No; // a file that failed compiles again with the next call, which can report it
      confirmed += done, differ += s == Done && !f.cut, cut += f.cut;
      f.cut &= !done;
      if (done) f.proven = g.generation, f.proven_layer = layer, g.compiled.push_back(i);
      if (s != Same || f.part) g.linked = false;
      for (unsigned k = 0; k < f.shares && f.part == File::Shares; ++k)
        for (const char *ext : {".o", ".d", ".in", ".log"}) unlink(object(i, share_ext(k, ext).c_str()).c_str());
      f.part = File::None, f.base = done;
    }
  g.confirming.clear();
  learn_dependencies();
  if (link)
    for (unsigned i : replace_missing()) g.files[i].built = Unconfirmed, g.needed.insert(i); // compiles right after this
  unsigned left = std::count_if(g.files.begin(), g.files.end(), [](auto &f) { return f.built == Unconfirmed; });
  bool all = std::all_of(g.files.begin(), g.files.end(), [](auto &f) { return f.built == Yes; });
  bool failed = false;
  if (link && !g.linked && all) {
    failed = !link_program();
    if (!failed) g.linked = true, g.program = stamp(g.out);
  }
  std::ofstream log(g.objdir + "/confirm.log", std::ios::app);
  log << (link ? "" : "cancelled: ") << confirmed << " files compiled after the answer, " << differ << " objects changed, " << cut << " had old functions taken out" << (failed ? ", LINK FAILED" : "");
  if (link && left) log << ", " << left << " more to compile";
  log << "\n";
  save_state();
  if (link) back_up();
}

static void cancel_confirming() {
  if (!g.confirming.empty()) {
    g.shared->cancel = g.stale_claims = true;
    // Again and again, as a compiler may be starting just now.
    for (int layer : g.confirming_layers) {
      pollfd p[2] = {{g.pipes[layer][0], POLLIN, 0}, {g.layers[layer].pidfd, POLLIN, 0}};
      do {
        for (int l : g.confirming_layers)
          for (auto &r : g.shared->running[l])
            if (pid_t pid = r) kill(pid, SIGKILL);
      } while (g.layers[layer].compiling && poll(p, 2, 2) <= 0);
      finish_compiling(layer);
    }
    g.confirming_layers.clear();
    end_confirming(false);
  }
  for (unsigned i : std::exchange(g.needed, {})) // the next program does not link without these
    if (g.files[i].built == Unconfirmed) g.files[i].built = No;
}

// ---------------------------------------------------------------------------------------------
// The command and the server socket

static sockaddr_un address() {
  sockaddr_un a{};
  a.sun_family = AF_UNIX;
  snprintf(a.sun_path, sizeof a.sun_path, "%s/cwk.sock", g.objdir.c_str());
  return a;
}

struct Request {
  uint64_t key;
  char stop, verbose;
};

static void reply(int code) {
  fflush(nullptr);
  if (g.client >= 0) send(g.client, &code, sizeof code), close(g.client);
  g.client = -1;
  int null = open("/dev/null", O_RDWR);
  dup2(null, 0), dup2(null, 1), dup2(null, 2), close(null);
}

// Loads more headers until the next call comes. The caller sends its error stream along, so messages
// go straight there. Returns false when the server should end.
static bool next_call() {
  for (int minutes = 0;;) {
    load_next();
    if (!loading() && g.confirming.empty()) start_confirming();
    vector<pollfd> p = {{g.listener, POLLIN, 0}};
    if (loading()) p.push_back({g.pipes[g.layers.size() - 1][0], POLLIN, 0}), p.push_back({g.layers.back().pidfd, POLLIN, 0});
    vector<int> layers(g.confirming_layers.begin(), g.confirming_layers.end());
    size_t first = p.size();
    for (int l : layers) p.push_back({g.pipes[l][0], POLLIN, 0});
    int n = poll(p.data(), p.size(), 60 * 1000);
    if (n == 0 && (++minutes == 60 || access(address().sun_path, F_OK))) return false; // an hour without work, or no objdir
    if (n == 0) continue;
    if (n < 0) continue;
    if (!(p[0].revents & POLLIN)) {
      if (loading()) {
        loaded();
        continue;
      }
      for (size_t k = 0; k < layers.size(); ++k)
        if (p[first + k].revents) finish_compiling(layers[k]), g.confirming_layers.erase(layers[k]);
      if (g.confirming_layers.empty() && !g.confirming.empty()) end_confirming(true);
      continue;
    }
    int c = accept4(g.listener, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0) continue;
    Request r{};
    iovec io{&r, sizeof r};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
    msghdr m{};
    m.msg_iov = &io, m.msg_iovlen = 1, m.msg_control = control, m.msg_controllen = sizeof control;
    if (recvmsg(c, &m, MSG_CMSG_CLOEXEC) != sizeof r) {
      close(c);
      continue;
    }
    if (cmsghdr *h = CMSG_FIRSTHDR(&m); h && h->cmsg_type == SCM_RIGHTS) {
      int fd;
      memcpy(&fd, CMSG_DATA(h), sizeof fd);
      dup2(fd, 1), dup2(fd, 2), close(fd);
    }
    g.client = c;
    g.verbose = false; // what follows belongs to the last build
    cancel_confirming();
    g.verbose = r.verbose;
    if (!r.stop && r.key == g.key) return true;
    unlink(address().sun_path);
    reply(r.stop ? 0 : restart);
    return false;
  }
}

[[noreturn]] static void serve() {
  g.start = now();
  profile::init();
  signal(SIGPIPE, SIG_IGN); // a caller may leave before its answer
  g.shared = static_cast<Shared *>(mmap(nullptr, sizeof(Shared) + g.files.size() + max_units, PROT_READ | PROT_WRITE,
                                        MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  g.times = static_cast<Times *>(mmap(nullptr, sizeof(Times) * (g.files.size() + max_units), PROT_READ | PROT_WRITE,
                                      MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  for (auto &p : g.pipes)
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, p)) perror("cwk"), _exit(1);
  sem_init(&g.shared->slots, 1, g.jobs);
  g.claims.init(g.files.size());
  restore();
  load_state();
  for (auto &f : g.files)
    if (!g.stamps.count(f.path)) g.stamps[f.path] = stamp(f.path);
  Layer base;
  base.popular = true;
  fflush(nullptr);
  base.pid = fork();
  if (base.pid == 0) {
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    // Layers outlive the call that started them, so they must not hold its output open.
    int in = open("/dev/null", O_RDONLY), log = open((g.objdir + "/layers.log").c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_APPEND, 0644);
    dup2(in, 0), dup2(log, 1), dup2(log, 2), close(in), close(log);
    run_clang();
  }
  base.pidfd = open_pidfd(base.pid);
  g.layers.push_back(base);
  choose_headers();
  if (answer(0) != 'R') {
    fprintf(stderr, "%scwk: Clang does not start with these flags\n", read_file(g.objdir + "/layers.log").c_str());
    reply(1);
    _exit(1);
  }
  g.layers[0].ready = true;
  int code;
  do {
    code = build();
    reply(code);
    g.idle = true;
    if (!g.once) load_next();
    learn_dependencies();
    if (g.unsaved) save_state(), back_up();
  } while (!g.once && next_call());
  drop_layers(0);
  profile::save(reinterpret_cast<uint64_t>(&run_clang));
  _exit(code);
}

// Asks a running server. Returns its exit code, or `restart` if a new one is needed.
static int ask(bool stop) {
  int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  sockaddr_un a = address();
  if (connect(s, reinterpret_cast<sockaddr *>(&a), sizeof a)) return close(s), stop ? 0 : restart;
  Request r{g.key, stop, g.verbose};
  iovec io{&r, sizeof r};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
  msghdr m{};
  m.msg_iov = &io, m.msg_iovlen = 1, m.msg_control = control, m.msg_controllen = sizeof control;
  cmsghdr *h = CMSG_FIRSTHDR(&m);
  h->cmsg_level = SOL_SOCKET, h->cmsg_type = SCM_RIGHTS, h->cmsg_len = CMSG_LEN(sizeof(int));
  int fd = 2, code = restart;
  memcpy(CMSG_DATA(h), &fd, sizeof fd);
  if (sendmsg(s, &m, 0) != sizeof r || !receive(s, &code, sizeof code)) code = restart;
  close(s);
  return code;
}

int main(int argc, char **argv) {
  llvm::sys::PrintStackTraceOnErrorSignal(argv[0]);
  bool stop = false, fresh = false;
  int i = 1;
  for (; i < argc && string(argv[i]) != "--"; ++i) {
    string a = argv[i];
    auto value = [&] { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "-j") g.jobs = std::clamp(atoi(value()), 1, max_jobs);
    else if (a == "-o") g.out = value();
    else if (a == "-objdir") g.objdir = value();
    else if (a == "-v") g.verbose = true;
    else if (a == "-once") g.once = true;
    else if (a == "-exact") g.exact = true;
    else if (a == "-objects") g.list_only = true;
    else if (a == "-fresh") fresh = true;
    else if (a == "-stop") stop = true;
    else return fprintf(stderr, "cwk: unknown option %s\n", a.c_str()), 2;
  }
  vector<string> c_files, c_flags;
  for (++i; i < argc; ++i) {
    llvm::StringRef a = argv[i];
    bool source = !a.starts_with("-") && (a.ends_with(".cc") || a.ends_with(".cpp") || a.ends_with(".cxx"));
    if (a.starts_with("-l") || a.starts_with("-L") || a.starts_with("-Wl,") ||
        (!a.starts_with("-") && (a.ends_with(".a") || a.ends_with(".so") || a.ends_with(".o")))) {
      g.libraries.push_back(a.str());
      continue;
    }
    bool c_source = !a.starts_with("-") && a.ends_with(".c");
    if (!source && !c_source) {
      if (a.starts_with("-O") && a != "-O0") g.exact = true; // names.h relies on calls that stay calls
      bool standard = a.starts_with("-std="), cxx = a.contains("++"); // there can be one for each language
      if (!standard || cxx) g.flags.push_back(a.str());
      if (!standard || !cxx) c_flags.push_back(a.str());
      continue;
    }
    char *real = realpath(argv[i], nullptr);
    if (!real) return perror(argv[i]), 1;
    if (c_source) c_files.push_back(real);
    else g.files.push_back({real});
    free(real);
  }
  if (g.files.empty() && !c_files.empty()) {
    g.c = g.exact = true; // names.h knows the rules of C++
    g.flags = c_flags;
    for (auto &f : c_files) g.files.push_back({f});
  } else if (!c_files.empty()) {
    g.c_part = {"/proc/self/exe", "-objects", "-objdir", g.objdir + "/c", "-o", c_objects(), "-j", std::to_string(g.jobs)};
    if (g.once) g.c_part.push_back("-once");
    g.c_part.push_back("--");
    g.c_part.insert(g.c_part.end(), c_flags.begin(), c_flags.end());
    g.c_part.insert(g.c_part.end(), c_files.begin(), c_files.end());
  }
  string target = llvm::sys::getDefaultTargetTriple();
  for (size_t k = 0; k < g.flags.size(); ++k)
    if (llvm::StringRef f = g.flags[k]; f.consume_front("--target=")) target = f.str();
    else if (f == "-target" && k + 1 < g.flags.size()) target = g.flags[k + 1];
  g.windows = llvm::Triple(llvm::Triple::normalize(target)).isOSBinFormatCOFF();
  start_up::on = !g.c;
  if (g.windows && g.out == "a.out") g.out = "a.exe";
  else if (g.windows && !g.list_only && !llvm::sys::path::has_extension(g.out)) g.out += ".exe";
  // A server fits one command in one directory, and one build of cwk.
  string all = std::to_string(stamp("/proc/self/exe").time);
  if (char *cwd = getcwd(nullptr, 0)) all += cwd, free(cwd);
  for (int k = 1; k < argc; ++k)
    if (string(argv[k]) != "-v" && string(argv[k]) != "-fresh") all += string("\n") + argv[k];
  // The PCH is already mapped in layer zero, below the layers that find_changes
  // can replace. A new PCH needs a new server, state file and backup key, even
  // when installed by rename with the same size and modification time.
  for (size_t k = 0; !stop && k < g.flags.size(); ++k) {
    if (g.flags[k] != "-include-pch" && g.flags[k] != "-Xclang=-include-pch") continue;
    if (++k < g.flags.size() && g.flags[k] == "-Xclang") ++k; // CMake
    if (k == g.flags.size()) return fprintf(stderr, "cwk: missing path after -include-pch\n"), 2;
    llvm::StringRef path = g.flags[k];
    path.consume_front("-Xclang=");
    struct stat st;
    if (stat(path.data(), &st)) return perror(path.data()), 1;
    all += "\nPCH " + std::to_string(st.st_dev) + ":" + std::to_string(st.st_ino) + ":" + std::to_string(st.st_size) +
           ":" + std::to_string(st.st_mtim.tv_sec) + ":" + std::to_string(st.st_mtim.tv_nsec) +
           ":" + std::to_string(st.st_ctim.tv_sec) + ":" + std::to_string(st.st_ctim.tv_nsec);
  }
  g.key = std::hash<string>()(all);
  if (!g.c_part.empty() && (stop || fresh)) {
    mkdir(g.objdir.c_str(), 0755);
    vector<string> cmd = g.c_part;
    cmd.insert(cmd.begin() + 1, stop ? "-stop" : "-fresh");
    if (!wait_ok(run(cmd)) && !stop) return 1;
  }
  if (fresh) { // nothing from earlier builds
    ask(true);
    unlink(state_file().c_str());
    if (string b = backup_folder(); !b.empty()) unlink((b + "/state").c_str());
  }

  if (!g.once) {
    int code = ask(stop);
    if (stop || code != restart) return code;
  }
  if (g.files.empty()) return fprintf(stderr, "cwk: no source files\n"), 2;
  // Large pages make the page tables small, and so make forking cheap.
#ifdef CWK_SYSTEM_MALLOC
  if (!getenv("GLIBC_TUNABLES")) {
    setenv("GLIBC_TUNABLES", "glibc.malloc.hugetlb=1", 1);
    execv("/proc/self/exe", argv);
  }
#endif
  mkdir(g.objdir.c_str(), 0755);
  if (g.once) serve();

  sockaddr_un a = address();
  unlink(a.sun_path);
  g.listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (bind(g.listener, reinterpret_cast<sockaddr *>(&a), sizeof a) || listen(g.listener, 8)) return perror("cwk: socket"), 1;
  int ends[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends)) return perror("cwk"), 1;
  if (fork() == 0) {
    setsid();
    g.client = ends[1];
    // The server outlives the caller, so it must not hold what it inherited: a lock, a pipe of make.
    vector<int> open_files;
    for (auto &e : std::filesystem::directory_iterator("/proc/self/fd")) open_files.push_back(atoi(e.path().filename().c_str()));
    for (int fd : open_files)
      if (fd > 2 && fd != g.listener && fd != g.client) close(fd);
    serve();
  }
  close(ends[1]);
  int code = 1;
  if (!receive(ends[0], &code, sizeof code)) fprintf(stderr, "cwk: the server ended early\n");
  return code;
}
