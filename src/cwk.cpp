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
#include "clang/Frontend/Utils.h"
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
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Module.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Transforms/IPO/GlobalDCE.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Signals.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"
#include "llvm/TargetParser/Host.h"
#include "spdlog/spdlog.h"
#include "spdlog/sinks/callback_sink.h"
#include "tpde-llvm/LLVMCompiler.hpp"

namespace llvm {
extern bool FoldingSetSparse; // patches/0002
}
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/Support/xxhash.h"
#include "stored.h"
#ifndef CWK_SYSTEM_MALLOC
#include "memory.h"
#endif
#include "changed.h"
#include "coff.h"
#include "join.h"
#include "keep.h"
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
  bool redefines = false;        // it has a #define before an #include
  bool cut = false;              // functions were taken out of its object
  bool base = false;             // objdir/N.text is what the object was made from, and nothing else changed (part.h)
  // Made: the program has the last object of this file and beside it only the functions that changed since (part.h).
  // Comments: only comments changed since the last object.
  // Shares: the program has one object for each share of the file.
  enum Part : char { None, Made, Comments, Shares, Merged } part = None;
  unsigned shares = 1, first_unit = 0;
  bool divisible = true;         // a share of it will do
  bool fresh = false;            // its object has the new code of every function that changed, though it is Unconfirmed
  Paths items;                   // the headers it includes outside of any #if, as #include arguments
  Paths waits;                   // shared headers that bring in something that it reaches, directly or not
};

constexpr int max_layers = 16;
// Same: compiled, and the object did not change. Replacing: about to put the new object in place. Whole: a part of the
// file will not do. Asked: the server asks for a part.
// Kept: done with the kept code of the file (see stored.h).
enum State : char { Unknown, Done, Same, Replacing, Failed, Unsafe, Whole, Asked, Kept, Stale };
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
  std::atomic<unsigned> gate[max_layers]; // 1 + the files that may start, 0 for all. The others wait for more headers
  std::atomic<bool> background, cancel;
  std::atomic<unsigned> part_size; // from twice as many instructions a file is cut into parts
  std::atomic<bool> spare;         // there are fewer files than threads
  std::atomic<unsigned> files, costed; // that compile now, and those of them in `costs`
  std::atomic<uint64_t> costs;         // what an edit reaches in them, see cost_of
  std::atomic<bool> swapped;       // the layers have old function bodies of the headers in objdir/swapped
  std::atomic<bool> lines_moved;   // and old line numbers of what comes after these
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
  static constexpr unsigned large = 1u << 30; // with optimisation: too large to be inlined, so a declaration will do
  static constexpr unsigned wanted = 1u << 29; // another file relies on the owner
  static constexpr unsigned marks = common | large | wanted;
  static unsigned file(unsigned owner) { return owner & ~marks; }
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
  void give(std::atomic<unsigned> &o, unsigned owner) { o = (o & marks) | wanted | owner; }
  // Whether this file should emit the function. It claims it if nobody has. For a unit, `whole` is its file, which it
  // can take over from.
  bool take(uint64_t key, unsigned file, bool compiler, unsigned whole) {
    auto *o = find(key, true);
    if (!o) return true;
    unsigned old = *o;
    for (;;) {
      bool mine = Claims::file(old) == file + 1;
      bool free = !Claims::file(old) || (whole != file && Claims::file(old) == whole + 1);
      unsigned now = (free ? (file + 1) | (old & marks) : mine ? old : old | wanted) | (compiler ? common : 0);
      if (now == old || o->compare_exchange_weak(old, now)) return free || mine;
    }
  }
  // These files compile again, and each of them may inline other functions than before. So what they had is free, and the
  // first one that needs it has it.
  void leave(const vector<unsigned> &files) {
    llvm::DenseSet<unsigned> all;
    for (unsigned i : files) all.insert(i + 1);
    for (size_t k = 0; k < slots; ++k)
      if (unsigned o = owners[k]; Claims::file(o) && all.count(Claims::file(o))) owners[k] = o & marks;
  }
  // Gives a function back that this file does not need, unless others rely on it.
  bool release(uint64_t key, unsigned file) {
    auto *o = find(key, false);
    if (!o) return false;
    unsigned old = *o;
    while (Claims::file(old) == file + 1 && !(old & wanted))
      if (o->compare_exchange_weak(old, old & marks)) return true;
    return false;
  }
};

struct Times {
  double start, end;
  int layer;
  double user, kernel;
  long faults;
  bool tpde;
  double front, templates, ir, attempt, llvm_backend, write;
  char rejection[256];
};

// Each gcov worker owns one slot in the existing shared Times mapping. CPU
// timers include nested work unless explicitly marked otherwise. Never send
// compiler diagnostics to stdout (also used for compiler protocol messages).
static Times *measured = nullptr;
static const bool measure_gcov = getenv("CWK_GCOV_PROFILE");

struct Layer {
  pid_t pid = -1;
  int pidfd = -1;
  bool ready = false, popular = false, bodies = false;
  bool compiling = false; // it does not listen until it has answered
  int64_t began = 0;
  vector<string> items; // what it includes, one #include argument each
  Paths headers;        // the files it was the first to read
  Paths unsure;         // those of them that changed in the meantime, so that it can have either text
};

constexpr int restart = 100; // reply: this server does not fit the command

// The Clang side of patches/0003.
namespace clang {
extern bool (*EmittedElsewhere)(llvm::StringRef MangledName, const FunctionDecl *FD);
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
  vector<string> gcov;           // -gcov-outputs: absolute gcov stem for each file
  vector<string> libraries;      // what the linker gets after the objects
  vector<string> linker;         // how the driver of Clang runs the linker. An empty argument stands for the objects
  bool verbose = false, once = false, exact = false, optimised = false, passes_disabled = false;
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
  vector<Group> in_order; // the groups before a change put some items last
  Paths moved_up;         // the items that load earlier than before for that
  struct LastObject {
    string inlined; // which functions are inside of others in it
    File::Part part;
    bool fresh, base, cut;
  };
  std::map<unsigned, LastObject> last_objects;         // files with a .was.o
  std::unordered_map<string, string> inlined_in_kept;  // the same for the objects in `kept`
  Paths swapped;          // headers with new function bodies that the layers do not have yet
  std::set<unsigned> reading; // files that read these headers themselves
  std::set<unsigned> trying; // files of which nothing but functions changed, perhaps
  bool keep_order = false; // some items need others before them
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
  // Names, each with a number that also stands for its kind.
  struct Names {
    vector<string> all;
    vector<uint64_t> marks;
    using Now = vector<std::pair<uint64_t, llvm::StringRef>>;
    // `now` is what the object has now. Leaves only the new ones there and returns those that have gone.
    vector<string> update(Now &now) {
      llvm::DenseMap<uint64_t, bool> known(marks.size() * 2);
      for (uint64_t m : marks) known[m] = false;
      std::erase_if(now, [&](auto &n) {
        auto [it, fresh] = known.try_emplace(n.first, true);
        return it->second = true, !fresh;
      });
      vector<string> gone;
      size_t k = 0;
      for (size_t j = 0; j < all.size(); ++j)
        if (!known.lookup(marks[j])) gone.push_back(std::move(all[j]));
        else if (j != k++) all[k - 1] = std::move(all[j]), marks[k - 1] = marks[j];
      return all.resize(k), marks.resize(k), gone;
    }
    void add(uint64_t mark, string name) { marks.push_back(mark), all.push_back(std::move(name)); }
  };
  struct Object {
    Names defines, uses;          // its symbols
    Names inlined;                // functions that are part of its code even without optimization
    vector<string> asked, cannot; // functions that it was to have for the others, and those that it turned out not to have the body of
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
  std::map<string, unsigned> lost; // which file had them
  std::map<unsigned, vector<string>> kept; // with optimisation: objects with functions that a file no longer has (keep.h)
  bool blunt = false;             // this build has a changed header that may reach everything
  std::set<unsigned> needed;      // unconfirmed files that have to supply a function that no other file has now
  std::map<string, unsigned> given; // functions that were given to another file, which must still show that it has them
  bool symbols_known = false, stale_claims = false;
  unsigned units = 0, splits = 0; // used by this build
  std::set<unsigned> undivided;   // files that this build compiles whole
  bool linked = false, unsaved = false;
  bool few_threads = false; // for the linker
  pid_t updating = 0;       // see update_kept_code
  bool backed_up = false; // the backup has the same objects as objdir
  vector<unsigned> compiled; // by the last build
  int64_t began = 0;         // when it began
  Stamp program; // the program as linked
  double start = 0;

  // Layers and compilers
  CompilerInstance *ci = nullptr;
  llvm::LLVMContext *context = nullptr;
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
  struct Added {
    FunctionDecl *decl;
    unsigned begin, close;
  };
  vector<Added> added;         // new functions
  std::set<string> fresh;      // words in new text that no header and no other place in the file has
  llvm::StringMap<bool> names; // linker names of these functions
  llvm::StringMap<string> twins; // constructors and destructors that are the same as another one
  part::Object old;
  stored::Code code; // with optimization, instead of the old object
  uint64_t code_id = 0;
  bool compact = false; // most of that code is not loaded, see stored::Index
  string new_code;      // of these functions
  vector<string> touched; // functions in it that come from a changed header
  vector<string> wanted;  // and those that the object has to have for others
  llvm::StringMap<bool> needed; // functions and variables that only this file can define
  bool other_errors = false; // errors outside of these functions

  bool has(llvm::StringRef name) const { return code.M ? code.has(name) && !names.count(name) && !stored::belongs(name, names) : old.has(name); }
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
// The length of the text of a function, or of the template it comes from.
static size_t text_size(const FunctionDecl *F) {
  if (auto *P = F->getTemplateInstantiationPattern()) F = P;
  if (const FunctionDecl *D; F->isDefined(D)) F = D;
  if (auto &late = g.ci->getSema().LateParsedTemplateMap; F->isLateTemplateParsed())
    if (auto i = late.find(F); i != late.end()) return i->second->Toks.size() * 4;
  auto &SM = g.ci->getSourceManager();
  auto [file, begin] = SM.getDecomposedExpansionLoc(F->getBeginLoc());
  auto [end_file, end] = SM.getDecomposedExpansionLoc(F->getEndLoc());
  return file == end_file && end > begin ? end - begin : 0;
}
static bool emitted_elsewhere(llvm::StringRef name, const FunctionDecl *F) {
  if (changes.on && changes.has(name)) return true;
  if (!name.starts_with("_Z")) return false; // see read_symbols
  // With optimisation, a file needs the bodies that it may inline.
  static const size_t body = getenv("CWK_BODY") ? atoi(getenv("CWK_BODY")) : 400;
  if (g.optimised && text_size(F) <= body)
    if (auto *o = g.claims.find(Claims::key(name), false); !o || !(*o & Claims::large)) return false;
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

// Visits the functions with a body, from what the module has to define to all that it uses.
template <class Visit> static void reach(llvm::Module &M, Visit visit) {
  using namespace llvm;
  SmallPtrSet<const Value *, 32> seen;
  SmallVector<const Value *, 32> todo;
  auto add = [&](const Value *V) {
    if (isa<Constant>(V) && !isa<ConstantData>(V) && seen.insert(V).second) todo.push_back(V);
  };
  for (auto &G : M.global_values())
    if (!G.isDeclaration() && !G.hasLinkOnceLinkage() && !G.hasAvailableExternallyLinkage()) add(&G);
  while (!todo.empty()) {
    const Value *V = todo.pop_back_val();
    auto *F = const_cast<Function *>(dyn_cast<Function>(V));
    if (F && !F->isDeclaration()) visit(*F);
    if (isa<User>(V)) for (const Use &U : cast<User>(V)->operands()) add(U);
    if (!F) continue;
    changes.code.index.each_use(*F, [&](GlobalValue &G) { add(&G); });
    for (const Instruction &I : instructions(*F))
      for (const Use &U : I.operands()) add(U);
  }
}

constexpr const char *light = "cwk-light"; // a function that still has to get the other passes
constexpr const char *claimed = "cwk-claimed"; // one that this file has claimed
static bool in_parts = false; // another process has the rest of this file
static bool only_changed = false; // the module has only the functions that an edit reaches
// The functions that any file which uses them can define.
struct Shareable {
  llvm::SmallPtrSet<const llvm::GlobalObject *, 16> aliased;
  Shareable(llvm::Module &M) {
    for (auto &A : M.aliases()) aliased.insert(A.getAliaseeObject());
  }
  // Every file has its own copy of a function with a C name, such as __clang_call_terminate, see read_symbols.
  bool operator()(const llvm::Function &F) const {
    return F.getName().starts_with("_Z") && F.hasLinkOnceODRLinkage() && !F.isDeclaration() && !aliased.count(&F) && (!F.getComdat() || F.getComdat()->getName() == F.getName());
  }
};
static bool may_share() { return g.optimised && !g.c && !g.windows && !getenv("CWK_DUPLICATES"); }
static void define_elsewhere(llvm::Function &F) { F.deleteBody(), F.setComdat(nullptr); }

// Clang puts the constructors or destructors of a class into one group. The linker keeps one group of each name, so all of
// them need the same functions, but here a file has only those that it uses. So each function gets a group of its own. One
// with an alias gets none, as the alias would have to be in every copy of the group.
static void separate_groups(llvm::Module &M) {
  if (!may_share()) return;
  llvm::SmallPtrSet<const llvm::GlobalObject *, 16> aliased;
  for (auto &A : M.aliases()) aliased.insert(A.getAliaseeObject());
  for (auto &F : M)
    if (auto *C = F.getComdat(); C && !F.hasLocalLinkage() && (aliased.count(&F) || C->getName() != F.getName())) F.setComdat(aliased.count(&F) ? nullptr : M.getOrInsertComdat(F.getName()));
}

// Functions that nothing here needs any more would still go through the first passes.
static void drop_unused(llvm::Module &M, const llvm::DenseSet<llvm::Function *> &used) {
  for (auto &F : M)
    if (!F.isDeclaration() && (F.hasAvailableExternallyLinkage() || F.hasLinkOnceLinkage()) && !used.count(&F) && !F.hasAddressTaken()) define_elsewhere(F);
}

// Drops them and loads the rest, if this is kept code.
static void load_used(llvm::Module &M) {
  bool loaded = true;
  llvm::DenseSet<llvm::Function *> used;
  reach(M, [&](llvm::Function &F) { loaded &= stored::Index::load(F), used.insert(&F); });
  drop_unused(M, used);
  for (auto &F : M)
    if (F.isMaterializable()) define_elsewhere(F);
  if (auto e = M.materializeAll(); e || !loaded) consumeError(std::move(e)), whole_file("the kept code");
  if (only_changed && getenv("CWK_VERIFY") && verifyModule(M, &llvm::errs())) whole_file("a part that is not valid");
}

// Nobody will inline this function, so it belongs to one file and the others have a declaration.
static void share_large(llvm::Function &F) {
  auto key = Claims::key(F.getName());
  bool mine = g.claims.take(key, g.unit, true, g.file);
  if (auto *o = g.claims.find(key, false)) o->fetch_or(Claims::large);
  if (!mine) return define_elsewhere(F);
  F.setLinkage(llvm::GlobalValue::WeakODRLinkage), F.addFnAttr(claimed), F.removeFnAttr(light);
}
static bool known_large(const llvm::Function &F) {
  auto *o = g.claims.find(Claims::key(F.getName()), false);
  return o && *o & Claims::large;
}

// With optimisation, sharing has two steps. Before: a function that is too large to be inlined belongs to one file, and
// the others have a declaration. Every file that uses a small one has its body.
static llvm::DenseSet<const llvm::Function *> reached_functions; // with changes.compact, else the others are gone
static void share_large_functions(llvm::Module &M) {
  using namespace llvm;
  if (!may_share()) return;
  static const unsigned small = getenv("CWK_SMALL") ? atoi(getenv("CWK_SMALL")) : 60;
  Shareable shared(M);
  // Other files already rely on what this one has claimed.
  for (auto &F : M)
    if (shared(F))
      if (auto *o = g.claims.find(Claims::key(F.getName()), false); o && (Claims::file(*o) ? Claims::file(*o) == unsigned(g.file) + 1 : *o & Claims::wanted && g.claims.take(Claims::key(F.getName()), g.unit, true, g.file)))
        F.setLinkage(GlobalValue::WeakODRLinkage), F.addFnAttr(claimed);
  DenseSet<Function *> used;
  reach(M, [&](Function &F) {
    used.insert(&F);
    if (!shared(F)) return;
    if (F.hasFnAttribute(Attribute::AlwaysInline) || (changes.code.index.size(F) <= small && !known_large(F))) return F.addFnAttr(light);
    share_large(F);
  });
  if (changes.compact) reached_functions.insert(used.begin(), used.end());
  else drop_unused(M, used);
}
// The rest of the kept code, if more than a few functions compile after all.
static void load_rest(llvm::Module &M) {
  if (changes.compact) load_used(M);
}
// The first passes remove most loads and stores, so only now it shows which functions are really small.
struct ShareCleanFunctions : llvm::PassInfoMixin<ShareCleanFunctions> {
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &) {
    using namespace llvm;
    static const unsigned most = getenv("CWK_CLEAN") ? atoi(getenv("CWK_CLEAN")) : 0;
    if (!most) return PreservedAnalyses::all();
    Shareable shared(M);
    DenseSet<Function *> used;
    reach(M, [&](Function &F) {
      used.insert(&F);
      if (!shared(F) || !F.hasFnAttribute(light) || F.hasFnAttribute(Attribute::AlwaysInline)) return;
      // Each part of a large file has this function, and only one of them should define it.
      if (in_parts ? known_large(F) : F.getInstructionCount() > most || known_large(F)) share_large(F);
    });
    drop_unused(M, used);
    return PreservedAnalyses::none();
  }
  static bool isRequired() { return true; }
};
// After inlining: of the small functions, those that something still calls belong to one file too.
struct ShareSmallFunctions : llvm::PassInfoMixin<ShareSmallFunctions> {
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &) {
    // Nor does a file have to keep a large function that it has inlined, if no other file has asked for it.
    for (bool more = !in_parts; more;) {
      more = false;
      for (auto &F : M)
        if (!F.isDeclaration() && F.use_empty() && F.hasWeakODRLinkage() && F.hasFnAttribute(claimed) && g.claims.release(Claims::key(F.getName()), g.unit))
          define_elsewhere(F), more = true;
    }
    Shareable shared(M);
    static const unsigned inlinable = getenv("CWK_INLINABLE") ? atoi(getenv("CWK_INLINABLE")) : 80;
    reach(M, [&](llvm::Function &F) {
      if (!shared(F)) return;
      auto key = Claims::key(F.getName());
      // Nobody will inline this one, so the files that come later do not need its body.
      bool too_large = F.getInstructionCount() > inlinable;
      if (g.claims.take(key, g.unit, true, g.file)) F.setLinkage(llvm::GlobalValue::WeakODRLinkage);
      else define_elsewhere(F);
      if (auto *o = too_large ? g.claims.find(key, false) : nullptr) o->fetch_or(Claims::large);
    });
    return llvm::PreservedAnalyses::none();
  }
  static bool isRequired() { return true; }
};
// Passes that have nothing to do in a function without branches.
static bool needs_branches(llvm::StringRef pass) {
  static const std::set<llvm::StringRef> all = {"JumpThreadingPass", "CorrelatedValuePropagationPass", "SCCPPass", "ConstraintEliminationPass", "TailCallElimPass", "SpeculativeExecutionPass",
                                                "MergedLoadStoreMotionPass", "ADCEPass", "DFAJumpThreadingPass", "LoopLoadEliminationPass", "LoopDistributePass", "LoopVectorizePass", "LoopUnrollPass", "LoopSinkPass"};
  return all.count(pass);
}
// The passes that a small function gets before inlining. Most are gone after it, so the others wait until then.
static bool cleans_up(llvm::StringRef pass) {
  static const std::set<llvm::StringRef> all = {"SROAPass", "EarlyCSEPass", "SimplifyCFGPass", "InstCombinePass", "LowerExpectIntrinsicPass", "MemCpyOptPass"};
  return all.count(pass);
}
static bool finishing = false;

static bool should_run(llvm::StringRef pass, const llvm::Function &F) {
  static llvm::DenseMap<const char *, std::pair<bool, bool>> known; // by the address of the name
  auto [it, added] = known.try_emplace(pass.data());
  if (added) it->second = {needs_branches(pass), cleans_up(pass)};
  auto [branches, cleanup] = it->second;
  if (branches && F.size() == 1) return false;
  static const bool all = getenv("CWK_FULL");
  if (all) return true;
  if (finishing) return F.hasFnAttribute(light);
  return cleanup || !F.hasFnAttribute(light);
}
struct Finishing : llvm::PassInfoMixin<Finishing> {
  bool on;
  Finishing(bool on) : on(on) {}
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &) {
    finishing = on;
    if (!on)
      for (auto &F : M) F.removeFnAttr(light), F.removeFnAttr(claimed);
    return llvm::PreservedAnalyses::all();
  }
  static bool isRequired() { return true; }
};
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
// With optimization that can be any function of which the module has the body.
static std::set<string> local_names;
static void find_inlined(const llvm::Module &M) {
  for (auto &F : M) {
    llvm::StringRef name = F.getName();
    if (changes.compact && (F.hasLinkOnceLinkage() || F.hasAvailableExternallyLinkage()) && !reached_functions.count(&F)) continue;
    if (F.isDeclaration() || F.hasExternalLinkage() || name.starts_with("_ZSt") || name.starts_with("_ZNSt") || name.starts_with("_ZNKSt") || name.starts_with("_ZN9__gnu_cxx") || name.starts_with("_mm")) continue;
    inlined_names.insert(name.str());
    if (F.hasLocalLinkage()) local_names.insert(name.str());
  }
}
static void write_inlined(const string &path, bool add = false) {
  auto names = inlined_names;
  if (string old = add ? read_file(path) : ""; !old.empty())
    for (llvm::StringRef rest = old, l; !rest.empty();) std::tie(l, rest) = rest.split('\n'), names.insert(l.str());
  string text;
  for (auto &name : names) text += name + "\n";
  if (text.empty()) unlink(path.c_str());
  else write_file(path, text.data(), text.size());
}
// CWK_PASS_TIMES: the processor time of each pass in each compiler, without what is nested, in objdir/times.PID. `front` is
// everything before the first pass, `code` everything after the last one.
struct PassTimes {
  struct Open {
    string name;
    double began, inside;
  };
  vector<Open> open;
  std::map<string, std::pair<double, unsigned>> all;
  double front = 0, last = 0, start = 0;
  const char *kind = "front";
  static double cpu() {
    timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
  }
  void begin(llvm::StringRef name) {
    double t = cpu();
    if (!front) front = t, prctl(PR_SET_NAME, "cwk-passes"); // perf shows each phase apart
    open.push_back({name.str(), t, 0});
  }
  void end() {
    if (open.empty()) return;
    double t = last = cpu(), whole = t - open.back().began;
    auto &x = all[open.back().name];
    x.first += whole - open.back().inside, ++x.second;
    open.pop_back();
    if (!open.empty()) open.back().inside += whole;
  }
  void write() {
    double t = cpu();
    std::ofstream out(g.objdir + "/times." + std::to_string(getpid()));
    out << kind << "\t" << (front ? front : t) - start << "\t1\ncode\t" << (last ? t - last : 0) << "\t1\n";
    for (auto &[name, x] : all) out << name << "\t" << x.first << "\t" << x.second << "\n";
  }
};
static PassTimes *pass_times = nullptr;

static void profile_worker(Times &t) {
  measured = &t;
  auto sink = std::make_shared<spdlog::sinks::callback_sink_st>([](const spdlog::details::log_msg &m) {
    auto &reason = measured->rejection;
    if (reason[0]) return;
    size_t i = 0;
    for (char c : m.payload) {
      if (i == sizeof(reason) - 1 || c == '\n') break;
      reason[i++] = c == '\t' || c == '\r' ? ' ' : c;
    }
    reason[i] = 0;
  });
  auto logger = std::make_shared<spdlog::logger>("cwk-worker", sink);
  logger->set_level(spdlog::level::err);
  spdlog::set_default_logger(std::move(logger));
}

// Interleaved Clang callbacks: charge outermost IR and instantiation spans
// separately (overlap is possible, neither is additive with front).
struct ScopeCpu {
  double *sum;
  double start;
  explicit ScopeCpu(double Times::*member) : sum(measured ? &(measured->*member) : nullptr) {
    if (sum) start = PassTimes::cpu();
  }
  ~ScopeCpu() { if (sum) *sum += PassTimes::cpu() - start; }
};
struct TemplateCpu : TemplateInstantiationCallback {
  unsigned depth = 0;
  double start = 0;
  void initialize(const Sema &) override {}
  void finalize(const Sema &) override {}
  void atTemplateBegin(const Sema &, const Sema::CodeSynthesisContext &C) override {
    if (C.Kind == Sema::CodeSynthesisContext::TemplateInstantiation && !depth++) start = PassTimes::cpu();
  }
  void atTemplateEnd(const Sema &, const Sema::CodeSynthesisContext &C) override {
    if (C.Kind == Sema::CodeSynthesisContext::TemplateInstantiation && depth && !--depth)
      measured->templates += PassTimes::cpu() - start;
  }
};
struct MarkCode : llvm::PassInfoMixin<MarkCode> {
  static bool isRequired() { return true; }
  llvm::PreservedAnalyses run(llvm::Module &, llvm::ModuleAnalysisManager &) {
    prctl(PR_SET_NAME, "cwk-code");
    return llvm::PreservedAnalyses::all();
  }
};
static void time_passes(llvm::PassBuilder &PB) {
  auto *PIC = PB.getPassInstrumentationCallbacks();
  if (!PIC || !pass_times) return;
  PB.registerOptimizerLastEPCallback([](llvm::ModulePassManager &PM, llvm::OptimizationLevel, llvm::ThinOrFullLTOPhase) { PM.addPass(MarkCode()); });
  PIC->registerBeforeNonSkippedPassCallback([](llvm::StringRef name, llvm::Any) { pass_times->begin(name); });
  PIC->registerAfterPassCallback([](llvm::StringRef, llvm::Any, const llvm::PreservedAnalyses &) { pass_times->end(); });
  PIC->registerAfterPassInvalidatedCallback([](llvm::StringRef, const llvm::PreservedAnalyses &) { pass_times->end(); });
  PIC->registerBeforeAnalysisCallback([](llvm::StringRef name, llvm::Any) { pass_times->begin(("analysis " + name).str()); });
  PIC->registerAfterAnalysisCallback([](llvm::StringRef, llvm::Any) { pass_times->end(); });
}
static uint64_t code_id = 0; // of the code that this process keeps, 0 for none. The notes about the object have the same number.
static changed::Recorder recorder;
struct EndNotes : llvm::PassInfoMixin<EndNotes> {
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &) { return recorder.end(M), llvm::PreservedAnalyses::all(); }
  static bool isRequired() { return true; }
};
static void add_notes(llvm::PassBuilder &PB) {
  using namespace llvm;
  auto *PIC = PB.getPassInstrumentationCallbacks();
  if (!PIC || !recorder.on) return;
  PB.registerOptimizerLastEPCallback([](ModulePassManager &MPM, OptimizationLevel, ThinOrFullLTOPhase) { MPM.addPass(EndNotes()); });
  auto inliner = [](StringRef pass) { return pass == "InlinerPass" || pass == "AlwaysInlinerPass"; };
  PIC->registerBeforeNonSkippedPassCallback([inliner](StringRef pass, Any unit) {
    if (inliner(pass)) recorder.inlining = true;
    else if (pass == "IPSCCPPass" || pass == "GlobalOptPass")
      if (auto *M = any_cast<const llvm::Module *>(&unit)) recorder.look(**M);
  });
  PIC->registerAfterPassCallback([inliner](StringRef pass, Any, const PreservedAnalyses &) { recorder.inlining &= !inliner(pass); });
  PIC->registerAfterPassInvalidatedCallback([inliner](StringRef pass, const PreservedAnalyses &) { recorder.inlining &= !inliner(pass); });
}
static void add_passes(llvm::PassBuilder &PB) {
  using namespace llvm;
  if (!may_share()) return;
  add_notes(PB);
  finishing = false;
  PB.registerPipelineEarlySimplificationEPCallback([](ModulePassManager &MPM, OptimizationLevel, ThinOrFullLTOPhase) { MPM.addPass(ShareCleanFunctions()); });
  PB.registerOptimizerEarlyEPCallback([&PB](ModulePassManager &MPM, OptimizationLevel level, ThinOrFullLTOPhase phase) {
    MPM.addPass(ShareSmallFunctions());
    MPM.addPass(GlobalDCEPass());
    MPM.addPass(Finishing(true));
    MPM.addPass(createModuleToFunctionPassAdaptor(PB.buildFunctionSimplificationPipeline(level, phase)));
    MPM.addPass(Finishing(false));
  });
  if (auto *PIC = PB.getPassInstrumentationCallbacks())
    PIC->registerShouldRunOptionalPassCallback([](StringRef pass, const auto &unit) {
      if (auto *F = any_cast<const Function *>(&unit)) return should_run(pass, **F);
      if (auto *L = any_cast<const Loop *>(&unit)) return should_run(pass, *(*L)->getHeader()->getParent());
      return true;
    });
}

// Cuts a large module into parts that several processes optimise at the same time. Each part defines some of the
// functions and can inline the others. The first part has the variables. Returns the functions of each part.
// Joining the parts would sort start-up code by group, so there it has no group. A guard variable still makes sure that
// a variable of many files is initialized once.
static void ungroup_initializers(llvm::Module &M) {
  using namespace llvm;
  auto *V = M.getNamedGlobal("llvm.global_ctors");
  auto *all = V && V->hasInitializer() ? dyn_cast<ConstantArray>(V->getInitializer()) : nullptr;
  if (!all) return;
  vector<Constant *> entries;
  for (auto &entry : all->operands()) {
    auto *E = cast<ConstantStruct>(entry);
    if (auto *F = dyn_cast<Function>(E->getOperand(1)->stripPointerCasts()); F && F->hasLocalLinkage()) F->setComdat(nullptr);
    entries.push_back(ConstantStruct::get(E->getType(), {E->getOperand(0), E->getOperand(1), Constant::getNullValue(E->getOperand(2)->getType())}));
  }
  V->setInitializer(ConstantArray::get(all->getType(), entries));
}

// The parts of a large file keep their objects for the next builds, named after a hash of their code before optimization.
// objdir/N.parts lists them, and with which function each part begins, so that an edit moves no function to another part.
struct Parts {
  static constexpr size_t most = 24; // objects to keep: those of the last three builds or more
  vector<string> objects;
  std::map<size_t, vector<string>> begins; // by the number of parts
  static string list(unsigned file) { return object(file, ".parts"); }
  static string name(unsigned file, uint64_t hash) {
    char text[32];
    snprintf(text, sizeof text, ".%016zx.part", size_t(hash));
    return object(file, text);
  }
  explicit Parts(unsigned file) {
    string text = read_file(list(file));
    for (llvm::StringRef rest = text, l; !rest.empty();) {
      std::tie(l, rest) = rest.split('\n');
      if (l.consume_front("O ")) objects.push_back(l.str());
      size_t n;
      if (l.consume_front("B ") && !l.consumeInteger(10, n)) begins[n].push_back(l.drop_front().str());
    }
  }
  void save(unsigned file) {
    for (size_t k = most; k < objects.size(); ++k) unlink(objects[k].c_str()), unlink((objects[k] + ".why").c_str());
    if (objects.size() > most) objects.resize(most);
    string text;
    for (auto &o : objects) text += "O " + o + "\n";
    for (auto &[n, names] : begins)
      for (auto &name : names) text += "B " + std::to_string(n) + " " + name + "\n";
    write_file(list(file), text.data(), text.size());
  }
  static void forget(unsigned file) {
    for (auto &o : Parts(file).objects) unlink(o.c_str()), unlink((o + ".why").c_str());
    unlink(list(file).c_str());
  }
};
static uint64_t *part_hashes = nullptr; // shared with the processes of the parts

// About how many instructions the optimiser has to deal with for this function, with those that it inlines.
static size_t cost_of(const llvm::Function &F, std::unordered_map<const llvm::Function *, size_t> &known) {
  if (auto it = known.find(&F); it != known.end()) return it->second;
  size_t cost = known[&F] = changes.code.index.size(F); // also what a recursive call counts
  changes.code.index.each_use(F, [&](llvm::GlobalValue &G) {
    if (auto *D = llvm::dyn_cast<llvm::Function>(&G); D && !D->isDeclaration())
      if (size_t more = cost_of(*D, known); more <= 400 || D->hasFnAttribute(llvm::Attribute::AlwaysInline)) cost += more;
  });
  for (auto &B : F)
    for (auto &I : B)
      if (auto *C = llvm::dyn_cast<llvm::CallBase>(&I))
        if (auto *D = C->getCalledFunction(); D && !D->isDeclaration())
          if (size_t more = cost_of(*D, known); more <= 400 || D->hasFnAttribute(llvm::Attribute::AlwaysInline)) cost += more;
  return known[&F] = cost;
}
static const changed::Object *last_code = nullptr; // from before the edit
static vector<llvm::DenseSet<llvm::Function *>> cut(llvm::Module &M) {
  using namespace llvm;
  const unsigned size = getenv("CWK_PART") ? atoi(getenv("CWK_PART")) : g.shared->part_size.load();
  if (g.c || g.windows || !size || !M.ifunc_empty() || M.getNamedMetadata("llvm.dbg.cu")) return {};
  vector<Function *> functions;
  size_t total = 0;
  for (auto &F : M) {
    if (F.isDeclaration() || F.hasAvailableExternallyLinkage() || F.hasLinkOnceLinkage()) continue;
    for (auto &B : F)
      if (B.hasAddressTaken()) return {};
    functions.push_back(&F);
    total += changes.code.index.size(F);
  }
  // Each part has to clean up the small functions again, so this only pays for files that would end after all others.
  size_t n = std::min<size_t>(max_shares, total / size);
  std::unordered_map<const Function *, size_t> costs, weights;
  auto weight = [&](Function *F) { // the size of the last machine code tells best how long a function takes
    auto [it, fresh] = weights.try_emplace(F);
    if (!fresh) return it->second;
    auto *y = last_code ? last_code->find(joining::base(F->getName())) : nullptr;
    return it->second = y && y->size ? std::max<size_t>(y->size, changes.code.index.size(*F)) : cost_of(*F, costs);
  };
  if (only_changed) { // a part that takes longer than all files do on all threads is the last one to end. None can be smaller than a function
    static const size_t least = getenv("CWK_PART_COST") ? atoi(getenv("CWK_PART_COST")) : 6000;
    size_t all = 0, largest = 0;
    for (auto *F : functions) all += weight(F), largest = std::max(largest, weight(F));
    const size_t seen = g.shared->costs += all, share = seen / ++g.shared->costed * g.shared->files / g.jobs;
    // The largest function starts first and has a part of its own. The other parts start later, so they get less.
    const size_t each = std::max({largest * 2 / 3, share, least}), rest = all - std::min(all, std::max(largest, each));
    n = std::min<size_t>(2 * max_shares, 1 + (rest + each / 2) / each);
    if (g.verbose) fprintf(stderr, "cwk: cost %zu, largest %zu: %s\n", all, largest, g.files[g.file].path.c_str());
  }
  if (n < 2) return {};
  for (auto &G : M.global_values()) // assembler code that needs a local name
    for (auto &A : M.getModuleInlineAsm())
      if (G.hasLocalLinkage() && G.hasName() && StringRef(A.Asm).contains(G.getName())) return {};
  if (g.verbose) fprintf(stderr, "cwk: %zu parts, %zu instructions: %s\n", n, total, g.files[g.file].path.c_str());
  ungroup_initializers(M);
  // The parts are different objects, so they need one name for what was local to the file.
  for (auto &G : M.global_values()) {
    if (!G.hasLocalLinkage() || G.isDeclaration() || G.getName().starts_with("llvm.")) continue;
    if (auto *V = dyn_cast<GlobalVariable>(&G); V && V->isConstant() && V->hasGlobalUnnamedAddr()) continue; // each has a copy
    G.setName((G.hasName() ? G.getName() : StringRef("local")) + ".cwk." + Twine(g.file));
    G.setLinkage(GlobalValue::ExternalLinkage);
    G.setVisibility(GlobalValue::HiddenVisibility);
  }
  vector<DenseSet<Function *>> parts(n);
  // An alias needs its function in the same object, and the first part has the aliases. It also has the variables, and what
  // initializes one of them can be in the same group.
  DenseSet<const GlobalObject *> aliased;
  for (auto &A : M.aliases()) aliased.insert(A.getAliaseeObject());
  auto fixed = [&](Function *F) { return aliased.count(F) || (F->getComdat() && F->getComdat()->getName() != F->getName()); };
  if (only_changed) { // nothing keeps these parts, so they can be even
    vector<size_t> load(n);
    vector<std::pair<size_t, Function *>> order;
    for (auto *F : functions)
      if (fixed(F)) parts[0].insert(F), load[0] += weight(F);
      else order.push_back({weight(F), F});
    std::stable_sort(order.begin(), order.end(), [](auto &a, auto &b) { return a.first > b.first; });
    for (auto &[cost, F] : order) { // part 1 starts first and part 0 last, so the largest function goes to part 1
      const size_t least = F == order[0].second ? 1 : std::min_element(load.begin(), load.end()) - load.begin();
      parts[least].insert(F), load[least] += cost;
    }
    erase_if(parts, [](auto &p) { return p.empty(); });
    return parts;
  }
  // As in the last build, unless a part has become much larger than the others.
  Parts known(g.file);
  vector<string> &begins = known.begins[n];
  size_t part = 0, largest = 0, sum = 0;
  if (begins.size() == n) {
    for (auto *F : functions) {
      if (fixed(F)) continue;
      if (part + 1 < n && F->getName() == begins[part + 1]) largest = std::max(largest, std::exchange(sum, 0)), ++part;
      sum += F->getInstructionCount();
    }
    largest = std::max(largest, sum);
  }
  const bool same = part == n - 1 && largest < total / n * 2;
  if (!same) begins.assign(n, "");
  part = 0;
  size_t done = 0;
  for (auto *F : functions) {
    if (fixed(F)) {
      parts[0].insert(F);
      continue;
    }
    if (same) part += part + 1 < n && F->getName() == begins[part + 1];
    else if (size_t next = std::min(n - 1, done * n / (total + 1)); next != part)
      while (part < next) begins[++part] = F->getName().str();
    parts[part].insert(F);
    done += F->getInstructionCount();
  }
  if (!same) known.save(g.file);
  return parts;
}

// Leaves out what the part does not use, so that its hash does not depend on it.
static uint64_t hash_part(llvm::Module &M) {
  using namespace llvm;
  for (bool more = true; more;) {
    more = false;
    auto drop = [&](GlobalValue &V) {
      V.removeDeadConstantUsers();
      if (!V.use_empty() || V.getName().starts_with("llvm.") || !(V.isDeclaration() || V.hasLocalLinkage() || V.hasAvailableExternallyLinkage() || V.hasLinkOnceLinkage())) return;
      V.eraseFromParent(), more = true;
    };
    for (auto &V : make_early_inc_range(M.globals())) drop(V);
    for (auto &F : make_early_inc_range(M)) drop(F);
  }
  for (auto &V : M.globals())
    if (V.hasPrivateLinkage()) V.setName(""); // these are numbered through the file
  string code;
  raw_string_ostream out(code);
  WriteBitcodeToFile(M, out);
  out.flush();
  return xxh3_64bits(code) ^ g.key;
}

static void keep_part(llvm::Module &M, const llvm::DenseSet<llvm::Function *> &mine, bool first) {
  using namespace llvm;
  if (!first) {
    M.setModuleInlineAsm(ArrayRef<llvm::Module::GlobalAsmFragment>());
    for (const char *name : {"llvm.global_ctors", "llvm.global_dtors", "llvm.used", "llvm.compiler.used"})
      if (auto *V = M.getNamedGlobal(name)) V->eraseFromParent();
    for (auto &A : make_early_inc_range(M.aliases())) {
      if (A.hasLinkOnceLinkage()) continue;
      GlobalValue *D;
      if (auto *T = dyn_cast<llvm::FunctionType>(A.getValueType())) D = Function::Create(T, GlobalValue::ExternalLinkage, A.getAddressSpace(), "", &M);
      else D = new GlobalVariable(M, A.getValueType(), false, GlobalValue::ExternalLinkage, nullptr, "", nullptr, A.getThreadLocalMode(), A.getAddressSpace());
      D->setVisibility(A.getVisibility());
      D->setDSOLocal(A.isDSOLocal());
      D->takeName(&A);
      A.replaceAllUsesWith(D);
      changes.code.index.replace(&A, D);
      A.eraseFromParent();
    }
    for (auto &V : M.globals())
      if (!V.isDeclaration() && !V.hasLocalLinkage() && !V.hasLinkOnceLinkage()) V.setLinkage(GlobalValue::AvailableExternallyLinkage), V.setComdat(nullptr);
  }
  for (auto &F : M)
    if (!F.isDeclaration() && !F.hasLinkOnceLinkage() && !F.hasAvailableExternallyLinkage() && !mine.count(&F)) {
      // This part can still inline it, unless it is too large for that.
      if (changes.code.index.size(F) > 60 && !F.hasFnAttribute(Attribute::AlwaysInline)) define_elsewhere(F);
      else F.setLinkage(GlobalValue::AvailableExternallyLinkage), F.setComdat(nullptr);
    }
  load_used(M);
}

static bool emit(llvm::Module &M, const string &path);
static bool emit_changed(llvm::Module &M, const string &path);

// Whether the object of an earlier build still fits. Which file has a small function is settled during the passes, so an
// object can lack one that belongs to this file now.
static bool still_fits(llvm::Module &M, const string &path) {
  using namespace llvm::ELF;
  llvm::DenseMap<uint64_t, bool> has; // by function: whether the object defines it or only uses it
  const string data = read_file(path);
  if (data.size() < sizeof(Elf64_Ehdr)) return false;
  auto *head = reinterpret_cast<const Elf64_Ehdr *>(data.data());
  auto *sections = reinterpret_cast<const Elf64_Shdr *>(data.data() + head->e_shoff);
  for (unsigned n = 0; n < head->e_shnum; ++n) {
    if (sections[n].sh_type != SHT_SYMTAB) continue;
    auto *symbols = reinterpret_cast<const Elf64_Sym *>(data.data() + sections[n].sh_offset);
    const char *names = data.data() + sections[sections[n].sh_link].sh_offset;
    for (size_t k = 1; k < sections[n].sh_size / sizeof(Elf64_Sym); ++k)
      if (symbols[k].getBinding() != STB_LOCAL) has[Claims::key(names + symbols[k].st_name)] = symbols[k].st_shndx != SHN_UNDEF;
  }
  Shareable shared(M);
  for (auto &F : M) {
    if (F.isDeclaration() || !shared(F)) continue;
    auto key = Claims::key(F.getName());
    auto it = has.find(key);
    if (it != has.end() && g.claims.take(key, g.unit, true, g.file) && !it->second) return false;
  }
  return true;
}

// Optimises the parts of a module in processes of their own and joins their objects.
static bool emit_parts(llvm::Module &M, const string &path, const vector<llvm::DenseSet<llvm::Function *>> &parts) {
  vector<pid_t> children;
  vector<string> command = {getenv("CWK_JOIN") ? getenv("CWK_JOIN") : "mold", "-r", "-o", path};
  bool ok = true;
  for (size_t k = 0; k < parts.size(); ++k) command.push_back(path + ".p" + std::to_string(k));
  fflush(nullptr);
  in_parts = true;
  static const bool reuse = !only_changed && !getenv("CWK_NO_REUSE");
  Parts known(g.file);
  part_hashes = static_cast<uint64_t *>(mmap(nullptr, sizeof(uint64_t) * max_shares, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  const double began = now();
  if (pass_times) pass_times->front = PassTimes::cpu();
  for (size_t k = 1; k <= parts.size(); ++k) { // the last turn is that of this process
    pid_t child = k < parts.size() ? fork() : 0;
    if (child > 0) { children.push_back(child); continue; }
    if (child < 0) { ok = false; break; }
    if (pass_times && k < parts.size()) *pass_times = {}, pass_times->kind = "part", pass_times->start = PassTimes::cpu();
    size_t part = k % parts.size();
    keep_part(M, parts[part], !part);
    unlink(command[4 + part].c_str()); // of a build that was stopped, and perhaps the same file as an object to keep
    bool made = false;
    string kept;
    if (reuse && part_hashes != MAP_FAILED) {
      kept = Parts::name(g.file, part_hashes[part] = hash_part(M));
      made = std::find(known.objects.begin(), known.objects.end(), kept) != known.objects.end() && still_fits(M, kept) && !link(kept.c_str(), command[4 + part].c_str());
      if (unlink((command[4 + part] + ".why").c_str()), made && code_id) made = !link((kept + ".why").c_str(), (command[4 + part] + ".why").c_str());
      if (!made) unlink(command[4 + part].c_str());
    }
    const bool old = made;
    if (!made && (made = emit(M, command[4 + part])) && !kept.empty())
      for (const char *kind : {"", ".why"}) unlink((kept + kind).c_str()), void(link((command[4 + part] + kind).c_str(), (kept + kind).c_str()));
    if (g.verbose) fprintf(stderr, "cwk: part %zu %s, %.3f s after the front end\n", part, old ? "is the same" : "is new", now() - began);
    if (k < parts.size()) {
      if (pass_times) pass_times->write();
      fflush(nullptr);
      _exit(made ? 0 : 1);
    }
    ok &= made;
  }
  for (pid_t child : children) {
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    ok &= WIFEXITED(status) && !WEXITSTATUS(status);
  }
  bool joined = false;
  if (static const bool linker = getenv("CWK_JOIN"); ok && !linker) {
    vector<string> data;
    string made;
    for (size_t k = 4; k < command.size(); ++k) data.push_back(read_file(command[k]));
    joined = joining::objects(data, made) && write_file(path, made.data(), made.size());
    if (!joined && g.verbose) fprintf(stderr, "cwk: the linker joins the parts: %s\n", path.c_str());
  }
  if (ok && !joined) {
    vector<char *> args;
    for (auto &a : command) args.push_back(a.data());
    args.push_back(nullptr);
    pid_t child = fork();
    if (!child) execvp(args[0], args.data()), _exit(127);
    int status = 1;
    while (child > 0 && waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    ok = child > 0 && WIFEXITED(status) && !WEXITSTATUS(status);
  }
  if (code_id && ok) {
    changed::Notes all;
    bool complete = true;
    for (size_t k = 4; k < command.size(); ++k) complete &= all.add(read_file(command[k] + ".why"));
    const string text = all.text();
    if (complete) write_file(path + ".why", text.data(), text.size());
  }
  for (size_t k = 4; k < command.size(); ++k) unlink(command[k].c_str()), unlink((command[k] + ".why").c_str());
  if (reuse && ok && part_hashes != MAP_FAILED) {
    vector<string> now;
    for (size_t k = 0; k < parts.size(); ++k) now.push_back(Parts::name(g.file, part_hashes[k]));
    for (auto &o : known.objects)
      if (std::find(now.begin(), now.end(), o) == now.end()) now.push_back(o);
    known.objects = now;
    known.save(g.file);
  }
  return ok;
}

// Machine code for one module: TPDE first, LLVM for what TPDE hands back and for debug information.
static uint64_t text_key(llvm::StringRef text) { return llvm::xxh3_64bits(text) ^ g.key; }
// Writes the code of a file for the next edit (see stored.h). With a free thread, another process does it. After an edit
// most threads wait for the last file.
static pid_t keeper = 0;
static uint64_t new_code_id() { return llvm::xxh3_64bits(std::to_string(now()) + "." + std::to_string(getpid())) | 1; }
static void keep_code(llvm::Module &M) {
  static const size_t least = getenv("CWK_KEEP_CODE") ? atoi(getenv("CWK_KEEP_CODE")) : 500; // instructions
  if (!may_share() || share.on || M.debug_compile_units_begin() != M.debug_compile_units_end()) return;
  size_t size = 0;
  for (auto &F : M) size += F.getInstructionCount();
  if (size < least) return;
  code_id = new_code_id();
  const bool aside = g.shared->spare || (changes.on && !g.shared->background);
  if (aside && (fflush(nullptr), keeper = fork())) return;
  const string code = stored::File{stored::bitcode(M), stored::Index::write(M), code_id, text_key(g.ci->getSourceManager().getBufferData(g.first))}.write();
  const string path = object(g.file, ".new.bc");
  const bool ok = write_file(path, code.data(), code.size());
  if (aside) _exit(!ok);
  if (!ok) unlink(path.c_str());
}
// Only the new functions. The server puts them into the kept code after the answer.
static void keep_change() {
  stored::Change c;
  c.base = changes.code_id, c.id = new_code_id(), c.text = text_key(g.ci->getSourceManager().getBufferData(g.first)), c.nameless = g.context->shouldDiscardValueNames();
  c.names = changes.names, c.twins = changes.twins, c.needed = changes.needed, c.wanted = changes.wanted, c.code = std::move(changes.new_code);
  const string all = c.write();
  if (write_file(object(g.file, ".new.add"), all.data(), all.size())) code_id = c.id;
}
// The code takes the place of the old one together with the object.
static void end_keeping(bool ok) {
  if (changes.compact) {
    const string made = object(g.file, ".new.add"), path = object(g.file, ".add");
    if (!ok || !code_id || rename(made.c_str(), path.c_str())) unlink(made.c_str());
    return;
  }
  int status = 0;
  if (keeper > 0)
    while (waitpid(keeper, &status, 0) < 0 && errno == EINTR) {}
  const string made = object(g.file, ".new.bc"), path = object(g.file, ".bc");
  if (!ok) return void(unlink(made.c_str()));
  if (!code_id || status || rename(made.c_str(), path.c_str())) unlink(made.c_str()), unlink(path.c_str());
  unlink(object(g.file, ".add").c_str());
}

static bool emit(llvm::Module &M, const string &path) {
  using namespace llvm;
  static bool divided = false;
  if (g.optimised && !divided) {
    divided = true;
    if (changes.compact) keep_change();
    else keep_code(M);
    g.ci->getCodeGenOpts().DisableLLVMPasses = g.passes_disabled;
    separate_groups(M);
    share_large_functions(M);
    find_inlined(M);
    write_inlined(::object(g.file, ".new.in"));
    if (code_id) g.ci->getCodeGenOpts().FunctionSections = true; // so that a function can leave the object
    if (changes.on && code_id && emit_changed(M, path)) return true;
    load_rest(M);
    if (auto parts = cut(M); !parts.empty()) return emit_parts(M, path, parts);
  }
  std::string err;
  const Target *T = TargetRegistry::lookupTarget(M.getTargetTriple(), err);
  if (!T) return false;
  std::unique_ptr<TargetMachine> TM(T->createTargetMachine(M.getTargetTriple(), g.ci->getTargetOpts().CPU,
                                                           join(g.ci->getTargetOpts().Features, ","), llvm::TargetOptions(),
                                                           Reloc::PIC_, std::nullopt, CodeGenOptLevel::None));
  if (!g.windows && !g.optimised) { // TPDE needs these passes first, and emitBackendOutput runs its own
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
  const char *skip = comparable ? "comparable" : debug ? "debug info" : g.windows ? "Windows" : g.optimised ? "optimized" : nullptr;
  if (!skip) {
    bool ok;
    {
      ScopeCpu attempt(&Times::attempt);
      auto C = tpde_llvm::LLVMCompiler::create(M.getTargetTriple());
      ok = C && C->compile_to_elf(M, buf);
    }
    if (ok) {
      g.times[g.unit].tpde = true;
      ScopeCpu write(&Times::write);
      return write_file(path, reinterpret_cast<char *>(buf.data()), buf.size());
    }
  }
  if (measured && !measured->rejection[0])
    snprintf(measured->rejection, sizeof measured->rejection, "%s", skip ? skip : "no diagnostic");
  ScopeCpu backend(&Times::llvm_backend);
  // The way of Clang itself, so that every code generation option is the one Clang would use.
  auto OS = std::make_unique<raw_fd_ostream>(path, *new std::error_code);
  if (OS->has_error()) return false;
  if (code_id) recorder.begin(M), M.getContext().setDiagnosticHandler(std::make_unique<changed::Watch>(recorder));
  // At -O0 EmitLLVMOnlyAction already ran the gcov pass. Running it again
  // doubles the counts. Optimised builds defer LLVM passes until here.
  if (!g.optimised) {
    g.ci->getCodeGenOpts().CoverageNotesFile.clear();
    g.ci->getCodeGenOpts().CoverageDataFile.clear();
  }
  emitBackendOutput(*g.ci, g.ci->getCodeGenOpts(), g.ci->getTarget().getDataLayoutString(), &M, Backend_EmitObj,
                    g.ci->getVirtualFileSystemPtr(), std::move(OS));
  if (const string text = recorder.notes.text(); code_id) write_file(path + ".why", text.data(), text.size());
  return !g.ci->getDiagnostics().hasErrorOccurred();
}

// The first line of the notes tells which object and which kept code they are about.
static string notes_key(const string &object, uint64_t code) { return std::to_string(llvm::xxh3_64bits(object)) + " " + std::to_string(code); }
static void finish_notes(const string &made) {
  const string path = object(g.file, ".why"), text = read_file(made + ".why");
  unlink((made + ".why").c_str()), unlink(path.c_str());
  if (!code_id || text.empty()) return;
  const string all = notes_key(read_file(made), code_id) + "\n" + text;
  write_file(path, all.data(), all.size());
  // Until now, any function of the module could be inside of another one. The local ones stay in the list, as the optimizer
  // knows more about them.
  changed::Notes notes;
  if (!notes.add(text)) return;
  std::set<string> inside;
  for (auto &name : inlined_names)
    if (auto *e = notes.find(name); local_names.count(name) || (e && !e->inside_of.empty())) inside.insert(name);
  inlined_names = std::move(inside);
  write_inlined(object(g.file, ".new.in"));
}

// Optimizes only what the edit can change, and puts it into the last object (see changed.h).
static vector<string> edited; // the functions with new code
static vector<double> steps;  // processor time after each step
static bool emit_changed(llvm::Module &M, const string &path) {
  using namespace llvm;
  static const bool off = getenv("CWK_WHOLE_PASSES");
  const double t = now();
  auto no = [&](const char *why) {
    if (g.verbose) fprintf(stderr, "cwk: every function: %s: %s\n", why, g.files[g.file].path.c_str());
    return false;
  };
  const string last = read_file(::object(g.file)), text = read_file(::object(g.file, ".why"));
  if (off || text.empty()) return no("no notes");
  auto [key, rest] = StringRef(text).split('\n');
  if (key != notes_key(last, changes.code_id)) return no("notes about another object");
  changed::Notes before;
  changed::Object old;
  if (!before.add(rest) || !old.read(last)) return no("the last object");
  changed::Plan plan{M, before, old, joining::shared_mark + std::to_string(g.file), std::to_string(code_id), 60, changes.code.index};
  static const bool explain = getenv("CWK_WHY");
  if (explain) plan.because = new StringMap<string>;
  const bool possible = plan.run(edited, changes.wanted);
  if (explain)
    for (auto &b : *plan.because) fprintf(stderr, "cwk: %s <- %s\n", b.first().str().c_str(), b.second.c_str());
  if (!possible) return no(plan.why);
  // From here on, the module is no longer complete.
  steps.push_back(PassTimes::cpu());
  only_changed = in_parts = true, last_code = &old;
  plan.reduce();
  if (auto e = M.materializeMetadata()) consumeError(std::move(e)), whole_file("the kept code");
  size_t size = 0;
  for (auto *F : plan.again) size += changes.code.index.size(*F);
  if (g.verbose) fprintf(stderr, "cwk: %zu functions again, %zu instructions, %.3f s: %s\n", plan.again.size(), size, now() - t, g.files[g.file].path.c_str());
  const string part = path + ".again";
  vector<string> objects;
  StringSet<> &replaced = plan.gone;
  if (!plan.again.empty()) {
    auto parts = cut(M); // each loads its own functions
    if (parts.empty()) load_used(M);
    if (!(parts.empty() ? emit(M, part) : emit_parts(M, part, parts))) return whole_file("a part that does not compile"), false;
    steps.push_back(PassTimes::cpu());
    objects.push_back(read_file(part));
    joining::Part made{objects[0]};
    if (!made.open()) whole_file("the new object");
    for (unsigned k = 1; k < made.symbol_count; ++k)
      if (auto &y = made.symbols[k]; y.getType() == ELF::STT_FUNC && y.st_shndx != ELF::SHN_UNDEF && y.getBinding() != ELF::STB_LOCAL)
        if (StringRef name = made.text + y.st_name; !joining::is_copy(name)) replaced.insert(joining::base(name));
  }
  objects.push_back(last);
  string all;
  if (plan.again.empty() && replaced.empty()) all = last;
  else if (!joining::objects(objects, all, &replaced)) whole_file("the last object does not take the new code");
  if (changed::Object made; !changes.wanted.empty() && (!made.read(all) || llvm::any_of(changes.wanted, [&](auto &name) { return !made.find(name); }))) whole_file("a function that others need");
  changed::Notes after;
  after.add(rest, [&](StringRef name) { return replaced.contains(name); });
  if (!plan.again.empty()) after.add(read_file(part + ".why"));
  const string notes = after.text();
  write_file(path + ".why", notes.data(), notes.size());
  unlink(part.c_str()), unlink((part + ".why").c_str());
  steps.push_back(PassTimes::cpu());
  if (g.verbose && steps.size() == 5)
    fprintf(stderr, "cwk: front end %.0f ms, merge %.0f, plan %.0f, passes %.0f, join %.0f: %s\n", steps[0] * 1e3, (steps[1] - steps[0]) * 1e3, (steps[2] - steps[1]) * 1e3, (steps[3] - steps[2]) * 1e3,
            (steps[4] - steps[3]) * 1e3, g.files[g.file].path.c_str());
  return write_file(path, all.data(), all.size());
}

// Writes the files that this one includes or uses. The server adds what those include.
static bool write_deps(SourceManager &SM, const string &path = "") {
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
  return write_file(path.empty() ? output(g.unit, ".d") : path, text.data(), text.size());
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
    if (!timed || (g.file >= 0 && !measured) || (Reason != EnterFile && Reason != ExitFile)) return;
    auto E = SM.getFileEntryRefForID(SM.getFileID(SM.getExpansionLoc(Loc)));
    charge(E ? path_of(E->getFileEntry()) : "-");
  }
  void write_times() {
    if (!timed) return;
    charge("templates");
    std::ofstream out(measured ? output(g.unit, ".headers") : g.objdir + "/header-times",
                      !measured && g.layer ? std::ios::app : std::ios::trunc);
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
  fflush(nullptr);
  string why; // the kept code did not do
  auto once = [&](unsigned i, unsigned worker) {
    g.times[i] = {now(), 0, g.layer};
    auto &running = g.shared->running[g.layer][worker % max_jobs];
    pid_t p = fork();
    if (p == 0) {
      start_process();
      g.unit = i, g.file = file_of(i);
      // CodeGenModule still references the invocation here. Set the names in
      // the child, before Release() creates llvm.gcov, including on retries.
      if (!g.gcov.empty()) {
        auto &opts = g.ci->getCodeGenOpts();
        opts.CoverageNotesFile = g.gcov[g.file] + ".gcno";
        opts.CoverageDataFile = g.gcov[g.file] + ".gcda";
      }
      if (measure_gcov && !g.gcov.empty()) profile_worker(g.times[i]);
      if (getenv("CWK_PASS_TIMES")) pass_times = new PassTimes, pass_times->start = PassTimes::cpu(), prctl(PR_SET_NAME, "cwk-front");
      if (g.unit != g.file) share.on = true, share.unit = g.shared->units[i - g.files.size()];
      llvm::FoldingSetSparse = false;
      profile::start();
      int fd = open(output(i, ".log").c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644);
      dup2(fd, 1), dup2(fd, 2), close(fd);
      if (!why.empty()) fprintf(stderr, "%s\n", why.c_str());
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
  auto one = [&](unsigned i, unsigned worker) {
    if (why.clear(); once(i, worker)) return true;
    if (!g.optimised || g.shared->cancel || g.shared->swapped || g.shared->state[i] != Whole) return false; // swapped: see compile_rest
    string log = g.verbose ? read_file(output(i, ".log")) : "";
    if (size_t at = log.find("cwk: the whole file: "); at != string::npos) why = log.substr(at, log.find('\n', at) - at);
    g.shared->state[i] = Unknown;
    return once(i, worker);
  };
  if (todo.size() == 1) return one(todo[0], 0);
  // One worker for each thread. A worker forks its compilers one after the other, so that copying the
  // page tables happens in parallel too.
  vector<pid_t> workers;
  // The first files are the largest, which end last. They do not wait for the large pages.
  const bool queue = todo.size() > 4; // a few that start again do not wait for all others
  const unsigned ahead = todo.size() > g.jobs && !g.collapsed ? std::min(g.jobs / 4, 8u) : 0;
  for (unsigned w = 0; w < std::min<size_t>(g.jobs, todo.size()) + ahead; ++w) {
    if (w == ahead && todo.size() > g.jobs) collapse_memory();
    pid_t p = fork();
    if (p == 0) {
      if (g.shared->background) setpriority(PRIO_PROCESS, 0, 10);
      for (bool more = true;; more = w >= ahead) {
        if (!more) _exit(0);
        for (unsigned gate; (gate = g.shared->gate[g.layer]) && g.shared->next[g.layer] >= gate - 1 && g.shared->next[g.layer] < todo.size() && !g.shared->cancel;) usleep(500);
        while (queue && sem_wait(&g.shared->slots)) {}
        unsigned k = g.shared->cancel ? todo.size() : g.shared->next[g.layer].fetch_add(1);
        if (k < todo.size() && one(todo[k], w)) return true;
        if (queue) sem_post(&g.shared->slots);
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

// Clang has no public way to tell whether the parser has read ahead. An explicit instantiation may name a private member.
template <auto Ahead, auto Macro> struct Private {
  friend bool has_read_ahead(const Preprocessor &PP) { return (PP.*Ahead)(); }
  friend bool in_macro(const Preprocessor &PP) { return bool(PP.*Macro); }
};
template struct Private<&Preprocessor::InCachingLexMode, &Preprocessor::CurTokenLexer>;
bool has_read_ahead(const Preprocessor &PP);
bool in_macro(const Preprocessor &PP);

// Functions that are used only by skipped ones would look unused.
static void ignore_unused() {
  auto &D = g.ci->getDiagnostics();
  for (const char *group : {"unused-function", "unused-member-function", "unneeded-internal-declaration", "unused-private-field",
                            "unused-const-variable", "undefined-internal", "undefined-inline"})
    D.setSeverityForGroup(diag::Flavor::WarningOrError, group, diag::Severity::Ignored);
}
// After an edit of nothing but function bodies in headers, the layers stay until the answer. They have most bodies as
// text, so a compiler puts the new text there.
struct NewBodies {
  struct Header {
    llvm::StringRef old;
    string now, path;
    vector<part::Hunk> hunks; // in the old text
    vector<bool> done;        // for each of them, whether it is in a function with a new body
  };
  llvm::DenseMap<FileID, Header> headers;
  llvm::DenseSet<FileID> made; // the texts of the new bodies

  [[noreturn]] static void stale_layer(const char *why) {
    if (g.verbose) fprintf(stderr, "cwk: headers in memory: %s\n", why);
    g.shared->state[g.unit] = Stale;
    fflush(nullptr);
    _exit(0);
  }

  // The header of a function and its body in both texts, if it changed.
  Header *changed(const FunctionDecl *F, part::Range &was, part::Range &is) {
    SourceManager &SM = g.ci->getSourceManager();
    auto [file, at] = SM.getDecomposedExpansionLoc(F->getLocation());
    auto it = headers.find(file);
    if (it == headers.end() || it->second.hunks.empty()) return nullptr;
    Header &H = it->second;
    if (std::none_of(H.hunks.begin(), H.hunks.end(), [&, at = at](auto &h) { return h.end >= at; })) return nullptr;
    const LangOptions &options = g.ci->getLangOpts();
    FunctionTypeLoc type = F->getFunctionTypeLoc();
    if (!type || type.getRParenLoc().isInvalid() || F->getLocation().isMacroID() || type.getRParenLoc().isMacroID()) {
      const unsigned end = SM.getDecomposedExpansionLoc(F->getEndLoc()).second;
      if (std::none_of(H.hunks.begin(), H.hunks.end(), [&, at = at](auto &h) { return h.end >= at && h.begin <= end; })) return nullptr;
      stale_layer("a function of a header that a macro makes");
    }
    const unsigned end = SM.getFileOffset(type.getRParenLoc()) + 1;
    auto range = part::definition(H.old, end, options);
    if (!range) {
      if (std::none_of(H.hunks.begin(), H.hunks.end(), [&](auto &h) { return h.end >= end && h.begin <= SM.getDecomposedExpansionLoc(F->getEndLoc()).second; })) return nullptr;
      stale_layer("a function of a header with another form");
    }
    if (std::none_of(H.hunks.begin(), H.hunks.end(), [&](auto &h) { return h.end > range->begin && h.begin <= range->close; })) return nullptr;
    auto after = part::definition(H.now, part::old_offset(H.hunks, end), options);
    if (!after || after->begin != part::old_offset(H.hunks, range->begin) || after->close != part::old_offset(H.hunks, range->close))
      stale_layer("a function of a header ends elsewhere");
    return was = *range, is = *after, &H;
  }
  // Whether a macro is now what it was at a place in a header.
  bool same_macro(const IdentifierInfo *II, SourceLocation at, llvm::DenseSet<const IdentifierInfo *> &seen) {
    if (!II || !II->hadMacroDefinition() || !seen.insert(II).second) return true;
    if (II->getName() == "__COUNTER__") return false;
    auto &PP = g.ci->getPreprocessor();
    auto *D = PP.getLocalMacroDirectiveHistory(II);
    if (!D || D->getPrevious() || !isa<DefMacroDirective>(D)) return false;
    auto *M = D->getMacroInfo();
    if (!M->isBuiltinMacro() && D->getLocation().isValid() && !g.ci->getSourceManager().isBeforeInTranslationUnit(D->getLocation(), at)) return false;
    return llvm::all_of(M->tokens(), [&](const Token &t) { return same_macro(t.isAnnotation() || t.isLiteral() ? nullptr : t.getIdentifierInfo(), at, seen); });
  }
  // Reads the new body of a function as if it stood where the old one ends.
  CachedTokens read(Header &H, part::Range was, part::Range is, SourceLocation at) {
    SourceManager &SM = g.ci->getSourceManager();
    auto &PP = g.ci->getPreprocessor();
    llvm::DenseSet<const IdentifierInfo *> seen;
    const string body = H.now.substr(is.begin, is.close + 1 - is.begin);
    for (auto &[kind, word] : part::tokens(body, g.ci->getLangOpts()))
      if (kind == tok::raw_identifier && !same_macro(PP.getIdentifierInfo(word), at, seen)) stale_layer("a macro that has changed since");
    if (llvm::StringRef(H.path).find_first_of("\"\\\n") != llvm::StringRef::npos) stale_layer("the name of a header");
    static const char *last = "cwk_end_of_a_new_body";
    const string text = "#line " + std::to_string(1 + llvm::StringRef(H.now).take_front(is.begin).count('\n')) + " \"" + H.path + "\"\n" + body + "\n" + last + "\n";
    FileID file = SM.createFileID(llvm::MemoryBuffer::getMemBufferCopy(text, H.path), SrcMgr::C_User, 0, 0, at);
    const bool ahead = has_read_ahead(PP);
    if (ahead) PP.RemoveTopOfLexerStack(); // what the parser has read ahead stays for later
    if (!PP.getCurrentLexer() && !in_macro(PP)) stale_layer("no place to read a new body");
    if (PP.EnterSourceFile(file, nullptr, at)) stale_layer("a new body without a file");
    CachedTokens tokens;
    for (Token t;;) {
      PP.Lex(t);
      if (t.is(tok::eof) || t.isAnnotation()) stale_layer("a new body that is not complete");
      if (t.is(tok::identifier) && t.getIdentifierInfo()->isStr(last)) break;
      // Everything in it is where the old one ends, for the names that it can see.
      t.setLocation(SM.createExpansionLoc(SM.getSpellingLoc(t.getLocation()), at, at, t.getLength()));
      tokens.push_back(t);
    }
    PP.RemoveTopOfLexerStack();
    if (ahead) PP.EnableBacktrackAtThisPos(), PP.CommitBacktrackedTokens(); // this puts it in front again
    if (tokens.empty() || !tokens.back().is(tok::r_brace) || g.ci->getDiagnostics().hasErrorOccurred()) stale_layer("a new body that is not complete");
    tokens.front().setFlagValue(Token::StartOfLine, false);
    made.insert(file);
    for (size_t k = 0; k < H.hunks.size(); ++k)
      if (H.hunks[k].end > was.begin && H.hunks[k].begin <= was.close) H.done[k] = true;
    return tokens;
  }
  // Takes the body out. The parser would find the variables of the old one next to those of the new one.
  static void empty(FunctionDecl *F) {
    F->setBody(nullptr);
    vector<Decl *> inside(F->decls_begin(), F->decls_end());
    for (Decl *D : inside)
      if (!isa<ParmVarDecl>(D) && D->getLexicalDeclContext() == F) F->removeDecl(D);
  }
  // A function that the layer has parsed goes back to one of which only the text is known.
  void unparse(FunctionDecl *F, Header &H, part::Range was, part::Range is) {
    SourceManager &SM = g.ci->getSourceManager();
    Sema &S = g.ci->getSema();
    auto *body = dyn_cast<CompoundStmt>(F->getBody());
    if (!body || body->hasStoredFPFeatures() || F->isConstexpr() || F->getReturnType()->getContainedDeducedType()) stale_layer("a function of a special kind");
    // The linker names of what is inside of a function have numbers, which would go on from the old body.
    std::set<llvm::StringRef> inside;
    for (Decl *D : F->decls()) {
      if (isa<TagDecl>(D)) stale_layer("a function with a class or a lambda");
      if (auto *V = dyn_cast<VarDecl>(D); V && V->isStaticLocal() && V->getIdentifier()) inside.insert(V->getName());
    }
    const llvm::StringRef text = llvm::StringRef(H.now).slice(is.begin, is.close + 1);
    for (auto &[kind, word] : part::tokens(text, g.ci->getLangOpts()))
      if (kind == tok::raw_identifier && inside.count(word)) stale_layer("a function with a static variable");
    auto late = std::make_unique<LateParsedTemplate>();
    late->Toks = read(H, was, is, SM.getLocForStartOfFile(SM.getDecomposedExpansionLoc(F->getLocation()).first).getLocWithOffset(was.close));
    late->D = F->getDescribedFunctionTemplate() ? static_cast<Decl *>(F->getDescribedFunctionTemplate()) : F;
    late->FPO = S.getCurFPFeatures();
    S.LateParsedTemplateMap[F] = std::move(late);
    empty(F);
    F->setLateTemplateParsed(true);
    // The same for what templates made of it.
    vector<FunctionDecl *> copies;
    if (auto *T = F->getDescribedFunctionTemplate())
      for (auto *C : T->specializations()) copies.push_back(C);
    if (auto *R = dyn_cast<CXXRecordDecl>(F->getDeclContext()); R && R->getDescribedClassTemplate())
      for (auto *C : R->getDescribedClassTemplate()->specializations())
        for (auto *M : C->methods())
          if (auto *P = M->getInstantiatedFromMemberFunction(); P && P->getCanonicalDecl() == F->getCanonicalDecl()) copies.push_back(M);
    for (auto *C : copies) {
      const FunctionDecl *D = nullptr;
      if (!C->isDefined(D) || !D->getBody()) continue;
      if (C->getTemplateSpecializationKind() != TSK_ImplicitInstantiation || llvm::any_of(D->decls(), [](Decl *I) { return isa<TagDecl>(I); })) stale_layer("a function that a template made");
      empty(const_cast<FunctionDecl *>(D));
      S.PendingInstantiations.push_back({C, C->getPointOfInstantiation()});
    }
  }
  // Finds the functions in these headers that have a body.
  void find(DeclContext *DC, vector<FunctionDecl *> &found) {
    SourceManager &SM = g.ci->getSourceManager();
    for (Decl *D : DC->noload_decls()) {
      if (auto *A = dyn_cast<FriendDecl>(D)) D = A->getFriendDecl();
      if (auto *T = dyn_cast_or_null<TemplateDecl>(D)) D = T->getTemplatedDecl();
      if (!D || !headers.count(SM.getDecomposedExpansionLoc(D->getLocation()).first)) continue;
      if (auto *F = dyn_cast<FunctionDecl>(D)) {
        if (F->doesThisDeclarationHaveABody() && !F->isLateTemplateParsed() && !F->isImplicit()) found.push_back(F);
      } else if (auto *C = dyn_cast<DeclContext>(D); C && (C->isFileContext() || C->isRecord() || isa<LinkageSpecDecl>(D))) {
        find(C, found);
      }
    }
  }
  void run() {
    SourceManager &SM = g.ci->getSourceManager();
    std::set<string> paths;
    const string list = g.shared->swapped ? read_file(g.objdir + "/swapped") : "";
    for (llvm::StringRef rest = list, l; !rest.empty();)
      if (std::tie(l, rest) = rest.split('\n'); !l.empty()) paths.insert(l.str());
    if (paths.empty()) return;
    for (unsigned n = 0; n < SM.local_sloc_entry_size(); ++n) {
      auto &E = SM.getLocalSLocEntry(n);
      if (!E.isFile() || !E.getFile().getContentCache().OrigEntry) continue;
      string path = path_of(E.getFile().getContentCache().OrigEntry->getFileEntry());
      if (!paths.count(path)) continue;
      FileID file = SM.getFileID(SourceLocation::getFromRawEncoding(E.getOffset()));
      Header H{SM.getBufferData(file), read_file(path), path, {}, {}};
      auto hunks = part::compare(H.now, H.old, g.ci->getLangOpts());
      if (!hunks) stale_layer("a preprocessor line in a header");
      H.hunks = *hunks, H.done.resize(hunks->size());
      for (auto &h : *hunks)
        if (llvm::StringRef(H.now).slice(h.begin, h.end).count('\n') != H.old.slice(h.old_begin, h.old_end).count('\n')) g.shared->lines_moved = true;
      headers[file] = std::move(H);
    }
    vector<std::pair<FunctionDecl *, LateParsedTemplate *>> late;
    for (auto &[D, text] : g.ci->getSema().LateParsedTemplateMap)
      if (auto *F = const_cast<FunctionDecl *>(D); F->isLateTemplateParsed() && !text->Toks.empty() && headers.count(SM.getDecomposedExpansionLoc(F->getLocation()).first)) late.push_back({F, text.get()});
    part::Range was, is;
    for (auto &[F, text] : late)
      if (auto *H = changed(F, was, is)) text->Toks = read(*H, was, is, text->Toks.back().getLocation());
    if (llvm::all_of(headers, [](auto &h) { return llvm::all_of(h.second.done, [](bool d) { return d; }); })) return;
    vector<FunctionDecl *> parsed;
    find(g.ci->getASTContext().getTranslationUnitDecl(), parsed);
    for (auto *F : parsed)
      if (auto *H = changed(F, was, is)) unparse(F, *H, was, is);
    // The server only asks for this if nothing else changed since it read the header. A layer can have an older text.
    for (auto &[file, H] : headers)
      if (llvm::is_contained(H.done, false)) stale_layer("a change that is in no function");
  }
  // Everything that the new code defines has to have its new body.
  void check(const FunctionDecl *F) {
    if (const FunctionDecl *D = nullptr; !headers.empty() && F && F->isDefined(D) && D->getBody()) {
      SourceManager &SM = g.ci->getSourceManager();
      if (SourceLocation end = D->getBody()->getEndLoc(); end.isValid() && made.count(SM.getFileID(SM.getSpellingLoc(end)))) return;
      if (auto *T = D->getTemplateInstantiationPattern()) D = T;
      part::Range was, is;
      if (changed(D, was, is)) stale_layer("a function with its old body");
    }
  }
} new_bodies;

// If the server asks for a part of the file, finds the places that changed.
static void find_changed_functions(SourceManager &SM) {
  if (g.shared->state[g.unit] != Asked) return new_bodies.run();
  changes.text = SM.getBufferData(g.first);
  changes.base = read_file(object(g.file, ".text"));
  auto hunks = part::compare(changes.base, changes.text, g.ci->getLangOpts());
  auto give_up = [&](const char *why) {
    if (!g.optimised || g.shared->swapped) whole_file(why);
    if (g.verbose) fprintf(stderr, "cwk: the whole file: %s\n", why); // this compiler goes on with it
    changes.code.drop(), changes.compact = false, changes.touched.clear(), changes.wanted.clear();
    g.shared->state[g.unit] = Unknown;
  };
  if (!hunks) return give_up("a preprocessor line or a long comment");
  if (g.optimised) {
    stored::File kept;
    stored::Change last; // of an edit that the server has not put into the kept code
    if (!kept.read(read_file(object(g.file, ".bc")))) return give_up("no kept code");
    const string edit = read_file(object(g.file, ".add"));
    const bool pending = !edit.empty() && last.read(edit) && last.base == kept.id;
    if (pending) kept.id = last.id, kept.text = last.text;
    if (kept.text != text_key(changes.base)) return give_up("no kept code");
    changes.code_id = kept.id;
    if (!changes.code.read(std::move(kept.code), *g.context)) return give_up("the kept code");
    if (stored::Merge merge{changes.code, last.names, last.twins, last.needed, last.wanted}; pending && !merge.run(last.code)) return give_up("the last edit");
    static const bool whole = getenv("CWK_WHOLE_CODE");
    changes.compact = !pending && !whole && changes.code.index.read(kept.index, *changes.code.M);
    if (const auto touched = stored::Touched::read(read_file(g.objdir + "/touched")); !touched.empty())
      for (auto &F : *changes.code.M)
        if (!F.isDeclaration() && llvm::any_of(touched, [&](auto &t) { return t.matches(F.getName()); })) changes.touched.push_back(F.getName().str());
    const string wanted = read_file(object(g.file, ".want"));
    for (llvm::StringRef rest = wanted, name; !rest.empty();) {
      std::tie(name, rest) = rest.split('\n');
      changes.wanted.push_back(name.str());
      // Another file had it when this one was compiled, so Clang left its body out.
      if (!changes.code.has(name) && !llvm::is_contained(changes.touched, name)) changes.touched.push_back(name.str());
    }
  }
  if (hunks->empty() && changes.touched.empty() && changes.wanted.empty()) { // only comments
    g.shared->state[g.unit] = Same;
    _exit(0);
  }
  if (!g.optimised && !changes.old.read(read_file(object(g.file)))) whole_file("the old object");
  changes.on = true, changes.hunks = *hunks, changes.found.resize(hunks->size());
  for (auto &h : *hunks) {
    if (!part::tokens(llvm::StringRef(changes.base).slice(h.old_begin, h.old_end), g.ci->getLangOpts()).empty()) continue;
    auto &known = g.ci->getPreprocessor().getIdentifierTable();
    for (auto &[kind, word] : part::tokens(changes.text.slice(h.begin, h.end), g.ci->getLangOpts()))
      if (kind == tok::raw_identifier && known.find(word) == known.end() && !llvm::StringRef(changes.base).contains(word)) changes.fresh.insert(word.str());
  }
  g.shared->state[g.unit] = Whole; // should this compiler crash
  new_bodies.run();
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
    if (share.on) share.size = PP.getSourceManager().getBufferData(g.first).size() + 1, new_bodies.run(), ignore_unused();
    else find_changed_functions(PP.getSourceManager());
    DelayInlineBodies = false; // what the file defines itself, it mostly needs
    if (measured) {
      include_recorder->last = now();
      include_recorder->current.clear();
      include_recorder->times.clear();
      g.ci->getSema().TemplateInstCallbacks.push_back(std::make_unique<TemplateCpu>());
    }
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

  static bool in_file(const Decl *D) { return g.ci->getSourceManager().getDecomposedExpansionLoc(D->getLocation()).first == g.first; }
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
    if (mine && in_file(F)) share.functions.push_back(F);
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
    const bool inside = std::any_of(hunks.begin(), hunks.end(), [&, at = at](auto &h) { return h.begin <= at && at < h.end; });
    if (!inside && std::none_of(hunks.begin(), hunks.end(), [&, at = at](auto &h) { return h.begin > at; })) return true;
    FunctionTypeLoc type = F->getFunctionTypeLoc();
    if (!type || type.getRParenLoc().isInvalid()) return true;
    auto [end_file, end] = SM.getDecomposedExpansionLoc(type.getRParenLoc());
    if (end_file != g.first) return true;
    const LangOptions &options = g.ci->getLangOpts();
    auto range = part::definition(changes.text, end + 1, options);
    if (!range) return true;
    if (inside && isa<TranslationUnitDecl, NamespaceDecl>(F->getDeclContext()) && F->getIdentifier() && changes.fresh.count(F->getName().str()) && !F->hasAttrs()) {
      const unsigned begin = SM.getDecomposedExpansionLoc(F->getBeginLoc()).second;
      changes.added.push_back({F, begin, range->close});
      return false;
    }
    bool changed = false;
    for (size_t i = 0; i < hunks.size(); ++i)
      if (range->begin < hunks[i].begin && hunks[i].end <= range->close) changes.found[i] = changed = true;
    if (!changed) return true;
    if (F->hasAttr<AlwaysInlineAttr>() || F->hasAttr<GNUInlineAttr>() || F->hasAttr<ConstructorAttr>() || F->hasAttr<DestructorAttr>() ||
        F->hasAttr<AliasAttr>() || F->hasAttr<IFuncAttr>() || F->hasAttr<AsmLabelAttr>() || F->isMultiVersion())
      whole_file("an attribute");
    if (F->isConstexpr() || F->getReturnType()->getContainedDeducedType()) whole_file("a function whose callers depend on its body");
    // The function must have been there before, with the same beginning and end.
    auto before = part::definition(changes.base, part::old_offset(hunks, end + 1), options);
    if (!before || before->begin != part::old_offset(hunks, range->begin) || before->close != part::old_offset(hunks, range->close))
      whole_file("the function ends elsewhere");
    changes.functions.push_back({F, *range});
    return false;
  }
  // The functions with this name in a namespace or class, and in all instances if there are templates on the way.
  static void functions_in(DeclContext *DC, llvm::ArrayRef<string> path, const string &base, vector<FunctionDecl *> &all) {
    ASTContext &C = g.ci->getASTContext();
    auto add = [&](Decl *D) {
      if (auto *F = dyn_cast<FunctionDecl>(D)) all.push_back(F);
      if (auto *T = dyn_cast<FunctionTemplateDecl>(D)) all.insert(all.end(), T->spec_begin(), T->spec_end());
    };
    if (path.empty()) {
      auto *R = dyn_cast<CXXRecordDecl>(DC);
      if (R && base[0] == '~') return R->getDestructor() ? add(R->getDestructor()) : void();
      if (R && R->getDeclName() && R->getName() == base)
        for (Decl *D : R->decls())
          if (isa<CXXConstructorDecl>(D) || isa<FunctionTemplateDecl>(D)) add(D);
      for (NamedDecl *D : DC->lookup(&C.Idents.get(base))) add(D);
      return;
    }
    auto rest = path.drop_front();
    if (path[0] == "(anonymous namespace)") {
      NamespaceDecl *N = nullptr;
      if (auto *T = dyn_cast<TranslationUnitDecl>(DC)) N = T->getAnonymousNamespace();
      else if (auto *P = dyn_cast<NamespaceDecl>(DC)) N = P->getAnonymousNamespace();
      return N ? functions_in(N, rest, base, all) : void();
    }
    llvm::SmallVector<NamedDecl *, 4> found;
    for (NamedDecl *D : DC->lookup(&C.Idents.get(path[0]))) found.push_back(D);
    for (NamedDecl *D : found) {
      auto *R = dyn_cast<CXXRecordDecl>(D);
      if (auto *T = dyn_cast<TypedefNameDecl>(D)) R = T->getUnderlyingType()->getAsCXXRecordDecl();
      if (auto *N = dyn_cast<NamespaceDecl>(D)) functions_in(N, rest, base, all);
      else if (R && R->getDefinition()) functions_in(R->getDefinition(), rest, base, all);
      else if (auto *T = dyn_cast<ClassTemplateDecl>(D)) {
        llvm::SmallVector<ClassTemplateSpecializationDecl *, 16> instances(T->spec_begin(), T->spec_end());
        for (auto *I : instances)
          if (auto *X = I->getDefinition()) functions_in(cast<CXXRecordDecl>(X), rest, base, all);
      }
    }
  }

  // Finds the changed functions of headers that the kept code has, with their new bodies.
  vector<FunctionDecl *> touched_functions() {
    vector<FunctionDecl *> all;
    vector<string> missing;
    std::set<string> settled; // functions of the file itself, which have not changed
    for (auto &name : changes.touched) {
      if (changes.names.count(name) || settled.count(name)) continue;
      vector<string> path;
      string base;
      vector<FunctionDecl *> found;
      if (stored::path_of(name, path, base)) functions_in(g.ci->getASTContext().getTranslationUnitDecl(), path, base, found);
      bool there = false;
      for (auto *F : found) {
        if (F->isTemplated()) continue;
        llvm::StringMap<bool> names;
        add_names(*generator, F, names);
        if (!names.count(name)) continue;
        if (there = true; in_file(F)) {
          for (auto &n : names) settled.insert(n.first().str());
          break;
        }
        const FunctionDecl *D = nullptr;
        if (F->isDefined(D)) F = const_cast<FunctionDecl *>(D);
        if (F->hasAttr<AsmLabelAttr>() || F->hasAttr<GNUInlineAttr>() || F->isMultiVersion()) whole_file("an attribute");
        parse_now(F);
        if (!F->doesThisDeclarationHaveABody() && F->isTemplateInstantiation()) instantiate_now(F);
        if (F->isDefined(D)) F = const_cast<FunctionDecl *>(D);
        if (!F->hasBody()) whole_file("a function of a header without a body");
        for (auto &n : names) changes.names[n.first()] = false;
        all.push_back(F);
        break;
      }
      if (!there) missing.push_back(name);
    }
    for (auto &name : missing)
      if (!stored::belongs(name, changes.names)) whole_file(("a changed function that is not found: " + name).c_str());
    return all;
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
    ScopeCpu ir(&Times::ir);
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
      for (size_t i = 0; i < changes.hunks.size(); ++i) { // is there anything but new functions?
        if (changes.found[i]) continue;
        const auto &h = changes.hunks[i];
        string rest;
        for (unsigned at = h.begin; at < h.end; ++at)
          if (llvm::none_of(changes.added, [&](auto &f) { return at >= f.begin && at <= f.close; })) rest += changes.text[at];
        // Without a new function in it, even an empty difference is a change: a digit less, or no // any more.
        if (llvm::none_of(changes.added, [&](auto &f) { return f.begin < h.end && f.close >= h.begin; }) || !part::tokens(rest, g.ci->getLangOpts()).empty() ||
            !part::tokens(llvm::StringRef(changes.base).slice(h.old_begin, h.old_end), g.ci->getLangOpts()).empty())
          whole_file("a change outside of functions");
      }
      if (!changes.added.empty()) { // headers that only this file has can know the name too
        auto &SM = g.ci->getSourceManager();
        for (unsigned n = 0; n < SM.local_sloc_entry_size(); ++n) {
          auto &E = SM.getLocalSLocEntry(n);
          if (!E.isFile() || E.getOffset() <= SM.getLocForStartOfFile(g.first).getRawEncoding()) continue;
          if (auto text = E.getFile().getContentCache().getBufferDataIfLoaded())
            for (auto &f : changes.added)
              if (text->contains(f.decl->getName())) whole_file("a new function with a name that a header has");
        }
      }
      for (auto &f : changes.functions) add_names(*generator, f.decl, changes.names);
      for (auto &f : changes.added) add_names(*generator, f.decl, changes.names);
      for (auto &f : changes.added) MultiplexConsumer::HandleTopLevelDecl(DeclGroupRef(f.decl));
      for (auto *F : touched_functions()) F->addAttr(UsedAttr::CreateImplicit(C)), MultiplexConsumer::HandleTopLevelDecl(DeclGroupRef(F));
      if (g.ci->getDiagnostics().hasErrorOccurred()) return;
      for (auto &f : changes.functions) {
        Stmt *body = f.decl->getBody();
        if (!body || g.ci->getSourceManager().getDecomposedExpansionLoc(body->getEndLoc()).second != f.range.close) whole_file("the body ends elsewhere");
        f.decl->addAttr(UsedAttr::CreateImplicit(C)); // so that it is generated even if nothing here uses it
        MultiplexConsumer::HandleTopLevelDecl(DeclGroupRef(f.decl));
      }
    }
    if (share.on && !g.ci->getDiagnostics().hasErrorOccurred())
      for (auto *F : share.functions) {
        F->addAttr(UsedAttr::CreateImplicit(C));
        MultiplexConsumer::HandleTopLevelDecl(DeclGroupRef(F));
        add_names(*generator, F, share.names);
      }
    // Clang would optimise here, with all functions from headers still in the module. emit does it later.
    if (auto &options = g.ci->getCodeGenOpts(); g.optimised) g.passes_disabled = options.DisableLLVMPasses, options.DisableLLVMPasses = true;
    {
      ScopeCpu ir(&Times::ir);
      MultiplexConsumer::HandleTranslationUnit(C);
    }
    if (measured) include_recorder->write_times();
    if (g.ci->getDiagnostics().hasErrorOccurred() || !generator->GetModule()) return;
    if (!new_bodies.headers.empty())
      for (auto &F : *generator->GetModule())
        if (!F.isDeclaration()) new_bodies.check(dyn_cast_or_null<FunctionDecl>(generator->GetDeclForMangledName(F.getName())));
    if (changes.on)
      for (auto &F : *generator->GetModule())
        if (F.isDeclaration() && !F.use_empty() && !changes.has(F.getName())) find_twin(*generator, F.getName(), changes.twins);
    if (changes.on)
      for (auto &G : generator->GetModule()->global_values()) {
        if (!G.isDeclaration() || G.use_empty() || G.getName().starts_with("llvm.")) continue;
        auto *D = dyn_cast_or_null<ValueDecl>(generator->GetDeclForMangledName(G.getName()));
        auto *F = dyn_cast_or_null<FunctionDecl>(D);
        if (D && (!D->isExternallyVisible() || (F && std::any_of(F->redecls_begin(), F->redecls_end(), [](auto *R) { return R->hasSkippedBody(); })))) changes.needed[G.getName()] = true;
      }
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
  InferNoThrow = g.optimised;
  if (g.c) g.store_bodies = false; // C has no functions that several files define
  if (!g.c && !getenv("CWK_DUPLICATES")) {
    EmittedElsewhere = emitted_elsewhere; // see also share_large_functions
    InstantiateNow = instantiate_now;
  }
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
  // -MD/-MF would make every child overwrite the same file. Collect the
  // complete input set from the start, including PCH and shared headers.
  struct Inputs : DependencyCollector {
    bool needSystemDependencies() override { return true; }
  };
  std::shared_ptr<Inputs> inputs;
  if (!g.gcov.empty()) CI.addDependencyCollector(inputs = std::make_shared<Inputs>());
  if (getenv("CWK_PASS_TIMES")) CI.getCodeGenOpts().PassBuilderCallbacks.push_back(time_passes);
  if (g.optimised) CI.getCodeGenOpts().PassBuilderCallbacks.push_back(add_passes);
  else CI.getCodeGenOpts().PassBuilderCallbacks.push_back([](llvm::PassBuilder &PB) {
    PB.registerPipelineStartEPCallback([](llvm::ModulePassManager &MPM, llvm::OptimizationLevel) { MPM.addPass(FindInlined()); });
  });
  CI.createVirtualFileSystem();
  CI.createDiagnostics(new Messages(llvm::errs(), CI.getDiagnosticOpts()));
  // Clang maps large files into memory. An edit would change the text under a process that has read it, and with it
  // the numbers and strings in function bodies that are not parsed yet. "Volatile" files are copied instead.
  CI.createFileManager();
  CI.setSourceManager(new SourceManager(CI.getDiagnostics(), CI.getFileManager(), /*UserFilesAreVolatile=*/true));
  llvm::LLVMContext Ctx;
  g.context = &Ctx;
  Action act(&Ctx);
  bool ok = CI.ExecuteAction(act) && !CI.getDiagnostics().hasErrorOccurred();
  if (measured) measured->front = PassTimes::cpu();
  // Only compilers get here.
  if (template_times) template_times->write();
  if (g.file < 0) _exit(1);
  if (changes.on && g.optimised) {
    if (!ok && !changes.other_errors) g.shared->state[g.unit] = Failed, fflush(nullptr), _exit(1);
    const double t = now();
    steps.push_back(PassTimes::cpu());
    std::unique_ptr<llvm::Module> M = act.takeModule();
    if (!ok || !M) whole_file("an error elsewhere");
    stored::Merge merge{changes.code, changes.names, changes.twins, changes.needed, changes.wanted};
    if (changes.new_code = stored::bitcode(*M); !merge.run(changes.new_code)) whole_file(merge.why);
    edited = merge.edited, steps.push_back(PassTimes::cpu());
    if (g.verbose) fprintf(stderr, "cwk: %zu new functions in the kept code in %.3f s, %zu as before\n", merge.moved.size(), now() - t, merge.moved.size() - edited.size());
  } else if (changes.on) {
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
    std::unique_ptr<llvm::Module> M = changes.on ? std::move(changes.code.M) : act.takeModule();
    string made = object(g.file, ".new"), path = object(g.file);
    if (M && !g.optimised) write_inlined(object(g.file, ".new.in"));
    ok = M && emit(*M, made) && (changes.on || write_deps(CI.getSourceManager()));
    if (ok && inputs) {
      string deps = g.files[g.file].path + "\n";
      for (const auto &file : inputs->getDependencies())
        if (file != main_file && file != g.files[g.file].path) deps += file + "\n";
      ok = write_file(object(g.file, ".inputs"), deps.data(), deps.size());
    }
    if (g.optimised && ok) finish_notes(made);
    if (g.optimised) end_keeping(ok);
    if (pass_times) pass_times->write();
    M.release();
    string text = object(g.file, ".text"), new_text = text + ".new";
    auto &SM = CI.getSourceManager();
    llvm::StringRef used = SM.getBufferData(g.first);
    ok = ok && write_file(new_text, used.data(), used.size());
    // The list of inlined functions belongs to the object. This compiler can be stopped at any time, and the last object
    // then needs the last list.
    auto put_list = [] {
      const string list = object(g.file, ".in");
      if (rename(object(g.file, ".new.in").c_str(), list.c_str())) unlink(list.c_str());
    };
    if (!ok) unlink(object(g.file, ".new.in").c_str());
    if (ok && changes.on) {
      put_list();
      ok = !rename(new_text.c_str(), text.c_str()) && !rename(made.c_str(), path.c_str());
      if (ok) g.shared->state[g.unit] = Kept;
    } else if (ok && read_file(made) == read_file(path)) {
      unlink(made.c_str()), put_list();
      ok = !rename(new_text.c_str(), text.c_str());
      if (ok) g.shared->state[g.unit] = Same;
    } else if (ok) {
      g.shared->state[g.unit] = Replacing;
      put_list();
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

// Whether an answer of a layer is there, or comes in so many milliseconds.
static bool answers(int i, int wait) {
  pollfd p[2] = {{g.pipes[i][0], POLLIN, 0}, {g.layers[i].pidfd, POLLIN, 0}};
  return poll(p, 2, wait) > 0;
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
    if (g.layers[below].compiling) g.shared->gate[below] = 0, finish_compiling(below);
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
    if (g.layers[i - 1].compiling) // the files do not wait for another attempt
      for (auto &group : g.groups) group.popular = false;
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
    if (bad >= 0 && bad < int(items.size()) && g.moved_up.count(items[bad])) {
      // It did compile after the headers that now come later.
      if (g.verbose) fprintf(stderr, "cwk: the headers stay in their order, for %s\n", items[bad].c_str());
      g.keep_order = true, g.moved_up.clear();
      again({}, false);
      Paths have;
      for (auto &layer : g.layers) have.insert(layer.items.begin(), layer.items.end());
      g.groups = std::exchange(g.in_order, {});
      for (auto &group : g.groups) std::erase_if(group.items, [&](auto &item) { return have.count(item) || g.dropped.count(item); });
      std::erase_if(g.groups, [](auto &group) { return group.items.empty(); });
      if (g.layers[i - 1].compiling)
        for (auto &group : g.groups) group.popular = false;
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
  for (string kind, a, b; std::getline(info, kind, '\t');) {
    if (kind == "H") {
      std::getline(info, a);
      l.headers.insert(a);
      Stamp s = stamp(a);
      auto [it, fresh] = g.stamps.emplace(a, s);
      if (!fresh && it->second != s) l.unsure.insert(a); // the next look for changes deals with it
      if (s.time >= l.began) it->second = {}, l.unsure.insert(a);
      continue;
    }
    std::getline(info, a, '\t'), std::getline(info, b);
    if (kind == "I") g.item_path[a] = b;
    else g.graph[a].push_back(b);
  }
  l.ready = true;
  if (measure_gcov && !g.gcov.empty())
    std::ofstream(g.objdir + "/layer-times", std::ios::app) << i << "\t" << (clock_ns() - l.began) * 1e-9 << "\n";
  if (g.verbose) fprintf(stderr, "cwk: layer %d: %zu items, %zu files, %.3f s\n", i, l.items.size(), l.headers.size(), (clock_ns() - l.began) * 1e-9);
  if (l.bodies) send(g.pipes[i][0], "M", 1); // files start from here that cannot use the layers above
  load_next();
  if (!loading() && !g.layers.back().bodies) send(g.pipes[g.layers.size() - 1][0], "M", 1);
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
  vector<decltype(g.groups)::value_type> groups, in_order;
  vector<string> late;
  bool late_popular = false;
  for (size_t i = from; i < g.layers.size(); ++i) {
    if (g.layers[i].bodies) continue;
    in_order.push_back({g.layers[i].items, g.layers[i].popular});
    vector<string> keep;
    for (auto &item : g.layers[i].items) {
      bool bad = affected.count(g.item_path[item]);
      (bad ? late : keep).push_back(item);
      if (bad) late_popular |= g.layers[i].popular;
    }
    if (!keep.empty()) groups.push_back({keep, g.layers[i].popular});
  }
  drop_layers(from);
  ++g.generation;
  in_order.insert(in_order.end(), g.groups.begin(), g.groups.end());
  g.moved_up.clear();
  if (g.keep_order) return void(g.groups = in_order);
  for (auto &group : groups) g.moved_up.insert(group.items.begin(), group.items.end());
  g.in_order = in_order;
  g.groups.insert(g.groups.begin(), groups.begin(), groups.end());
  if (!late.empty()) {
    // After the popular ones, if a popular one is among them.
    auto at = late_popular ? std::find_if(g.groups.begin(), g.groups.end(), [](auto &x) { return !x.popular; }) : g.groups.end();
    g.groups.insert(at, {late, late_popular});
  }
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

// The layers read the headers of which they only had new function bodies.
static void read_swapped() {
  if (g.swapped.empty()) return;
  g.shared->swapped = false;
  replace_layers(std::exchange(g.swapped, {}));
  unlink((g.objdir + "/swapped").c_str());
}

static string macro_of(llvm::StringRef s) { return s.ltrim(" \t!(").take_while([](char c) { return llvm::isAlnum(c) || c == '_'; }).str(); }
// The X of #ifndef X and of #if !defined(X), without the #.
static string missing_macro(llvm::StringRef l) {
  if (l.consume_front("ifndef")) return macro_of(l);
  size_t at = l.find("defined");
  return l.starts_with("if") && at != llvm::StringRef::npos && l.take_front(at).contains('!') ? macro_of(l.drop_front(at + 7)) : "";
}

// What a file includes outside of any #if but an include guard, as #include arguments, in order.
static vector<string> includes_of(const string &path, bool *redefines = nullptr) {
  vector<string> all;
  string dir = path.substr(0, path.rfind('/') + 1), text = read_file(path);
  int depth = 0;
  string guard;
  bool conditions = false, defines = false;
  for (llvm::StringRef rest = text, l; !rest.empty();) {
    std::tie(l, rest) = rest.split('\n');
    l = l.ltrim();
    if (!l.consume_front("#")) continue;
    l = l.ltrim();
    if (l.starts_with("if")) {
      if (!depth++ && !std::exchange(conditions, true)) guard = missing_macro(l);
      continue;
    }
    if (l.starts_with("endif")) depth = std::max(0, depth - 1);
    const bool define = l.starts_with("define");
    if (!guard.empty() && define && macro_of(l.drop_front(6)) == guard) --depth;
    guard.clear();
    defines |= define;
    if (redefines && defines && l.starts_with("include")) *redefines = true;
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

static vector<string> include_dirs() {
  vector<string> dirs;
  for (size_t i = 0; i < g.flags.size(); ++i)
    for (llvm::StringRef option : {"-I", "-iquote", "-isystem"})
      if (llvm::StringRef f = g.flags[i]; f.consume_front(option)) dirs.push_back(f.empty() && i + 1 < g.flags.size() ? g.flags[i + 1] : f.str());
  return dirs;
}

// Puts headers in the order that lets the most work start early, and says after how much of all their text each one
// comes. A file can start when what it includes is there. The size of a header stands for the time that it takes.
static vector<std::pair<string, double>> order_headers(const std::set<string> &headers, const vector<vector<string>> &files, const vector<Paths> &bare) {
  struct Header {
    double size = 0;
    vector<int> all; // what it includes, directly or not, itself among them
    bool open = false, have = false;
  };
  vector<Header> known;
  std::unordered_map<string, int> ids;
  const vector<string> dirs = include_dirs();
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
  // A file cannot use a shared header that has already read one without a guard for it.
  for (size_t f = 0; f < files.size(); ++f)
    for (auto &path : bare[f])
      if (auto it = ids.find(path); it != ids.end())
        for (auto &n : left)
          for (auto &[item, id] : n.items)
            if (id >= 0 && std::count(known[id].all.begin(), known[id].all.end(), it->second)) g.files[f].avoid.insert(item);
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

// Whether a file can include this header again after the shared headers have read it: it has a guard, or only directives.
static bool guarded(const string &path) {
  string text = read_file(path), macro;
  bool comment = false, directive = false, only_directives = true, first = true;
  for (llvm::StringRef rest = text, l; !rest.empty();) {
    std::tie(l, rest) = rest.split('\n');
    l = l.trim();
    if (std::exchange(directive, directive && l.ends_with("\\"))) continue; // goes on with the directive above
    if (comment) {
      size_t end = l.find("*/");
      if (end == llvm::StringRef::npos) continue;
      comment = false, l = l.drop_front(end + 2).ltrim();
    }
    while (l.starts_with("/*") && !comment) {
      size_t end = l.find("*/", 2);
      comment = end == llvm::StringRef::npos;
      l = comment ? "" : l.drop_front(end + 2).ltrim();
    }
    if (l.empty() || l.starts_with("//")) continue;
    if (!l.starts_with("#")) {
      only_directives = false;
      continue;
    }
    directive = l.ends_with("\\");
    l = l.drop_front().ltrim();
    if (l.starts_with("pragma") && l.drop_front(6).trim().starts_with("once")) return true;
    if (l.starts_with("pragma") || l.starts_with("include")) continue;
    if (!macro.empty() && l.consume_front("define") && macro_of(l) == macro) {
      l = l.ltrim().drop_front(macro.size()).ltrim();
      if (first || l.empty() || l.starts_with("/")) return true; // a value would be a default for an option
    }
    if (!macro.empty()) first = false;
    macro = missing_macro(l);
    if (macro.empty()) first = false;
  }
  return only_directives;
}

// What a file includes. A header of the project without a guard stands for what it includes itself.
static vector<string> shareable_includes(const string &path, const vector<string> &dirs, std::unordered_map<string, vector<string>> &open, Paths &bare, int depth = 0) {
  vector<string> all;
  for (auto &item : includes_of(path)) {
    string name = item.substr(1, item.size() - 2), found = name[0] == '/' ? name : "";
    for (size_t i = 0; found.empty() && i < dirs.size(); ++i)
      if (string p = dirs[i] + "/" + name; !access(p.c_str(), R_OK)) found = p;
    if (found.empty() || depth > 8) { all.push_back(item); continue; }
    auto it = open.find(found);
    if (it == open.end()) {
      open[found] = {item};
      if (!guarded(found)) {
        auto inner = shareable_includes(found, dirs, open, bare, depth + 1);
        open[found] = inner;
      }
      it = open.find(found);
    }
    bool itself = it->second.size() == 1 && it->second[0].substr(1) == item.substr(1);
    if (itself || (it->second.size() == 1 && guarded(found))) all.push_back(item); // perhaps by another name
    else all.insert(all.end(), it->second.begin(), it->second.end()), bare.insert(found);
  }
  return all;
}

// Chooses the shared headers: what the files include outside of any #if, the most used ones first.
static void choose_headers() {
  std::unordered_map<string, int> at;
  vector<std::pair<string, int>> items; // in the order in which they first appear, as one may need what comes before it
  vector<vector<string>> includes;
  const vector<string> dirs = include_dirs();
  std::unordered_map<string, vector<string>> open;
  vector<Paths> bare;
  for (auto &f : g.files) {
    f.items.clear(), f.waits.clear(), f.redefines = false;
    includes_of(f.path, &f.redefines);
    includes.push_back(shareable_includes(f.path, dirs, open, bare.emplace_back()));
    for (auto &item : includes.back()) {
      if (!f.items.insert(item).second) continue;
      auto [i, first] = at.try_emplace(item, items.size());
      if (first) items.push_back({item, 0});
      ++items[i->second].second;
    }
  }
  // A coverage batch may contain independent programs. Speculatively loading
  // a header from a neighbour can add static initializers and phantom counters.
  // Only preload headers explicitly requested by every input, in source order.
  if (!g.gcov.empty()) {
    vector<string> common;
    for (auto &[item, n] : items)
      if (size_t(n) == g.files.size()) common.push_back(item);
    if (!common.empty()) g.groups.push_back({std::move(common), true});
    return;
  }
  std::stable_sort(items.begin(), items.end(), [](auto &a, auto &b) {
    bool sa = a.first[0] == '<', sb = b.first[0] == '<';
    return sa != sb ? sa : a.second > b.second;
  });
  const int popular = getenv("CWK_POPULAR") ? atoi(getenv("CWK_POPULAR")) : std::max<int>(1, g.files.size() / 70); // from 5 to 32 of 351 files, the first build takes the same time
  const int steps = getenv("CWK_STEPS") ? atoi(getenv("CWK_STEPS")) : 2; // each costs time, and lets more files start before all headers are there
  vector<string> library, others;
  std::set<string> project;
  for (auto &[item, n] : items)
    if (n < popular) others.push_back(item);
    else if (item[0] == '<') library.push_back(item);
    else project.insert(item);
  if (!library.empty()) g.groups.push_back({library, true});
  vector<string> group;
  int step = 1;
  for (auto &[item, part] : order_headers(project, includes, bare)) {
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
    if (g.c || g.windows || g.optimised || getenv("CWK_WHOLE") || (getenv("CWK_COMPARABLE") && !each)) return true; // part.h changes ELF objects of C++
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
    for (unsigned i : todo) g.shared->state[i] = layer > 0 && parts.count(i) ? Asked : Unknown;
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

static bool has_any(const Layer &l, const Paths &headers) {
  return std::any_of(headers.begin(), headers.end(), [&](auto &h) { return l.headers.count(h); });
}
// The last ready layer without a header that the file avoids.
static int layer_for(const File &f) {
  int best = 0;
  const bool itself = !g.swapped.empty() && g.reading.count(&f - g.files.data());
  for (int i = 1; i < int(g.layers.size()) && g.layers[i].ready; ++i) {
    auto &items = g.layers[i].items;
    if (itself && has_any(g.layers[i], g.swapped)) break;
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
static std::map<int, vector<unsigned>> compile_while_loading(vector<unsigned> &rest, const std::set<unsigned> &parts) {
  std::map<int, vector<unsigned>> started;
  const double began = now();
  int current = -1;
  // The thread that loads headers is what everything waits for, so it should not share its core.
  // With optimisation most of the time goes into what follows the headers, so in a full build a file does not wait for the
  // last few. After an edit, all files would read the same changed headers.
  const bool many = rest.size() > g.files.size() / 2, early = g.optimised && many;
  const unsigned share = g.optimised ? 100 : 50, may_miss = early ? 3 : 0;
  const unsigned most = std::max(1u, g.jobs * share / 100); // more slow down the reading of the headers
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
        g.shared->gate[current] = 0;
        rest.insert(rest.end(), files.begin() + n, files.end());
        files.resize(n);
      }
      current = layer;
      Paths coming;
      if (!last) coming.insert(g.layers.back().items.begin(), g.layers.back().items.end());
      for (auto &group : g.groups)
        if (group.popular && !last) coming.insert(group.items.begin(), group.items.end());
      std::map<int, vector<unsigned>> work;
      vector<unsigned> later, tail; // the tail starts here if the next headers do not compile
      for (unsigned i : rest) {
        const File &f = g.files[file_of(i)];
        auto comes = [&](auto &x) { return coming.count(x); };
        bool fits = f.avoid.empty() && unsigned(std::count_if(f.items.begin(), f.items.end(), comes) + std::count_if(f.waits.begin(), f.waits.end(), comes)) <= may_miss;
        int l = last ? layer_for(f) : fits ? layer : -1;
        if (last && started.count(l) && f.avoid.empty()) l = layer;
        const bool alone = many && f.redefines && weight(i) < 64 << 10; // it would only have to start again
        if (l < 0 && (early || alone) && !started.count(layer_for(f))) {
          l = layer_for(f); // another layer changes nothing for a file that avoids this one
          if (l == layer && !f.redefines) { tail.push_back(i); continue; }
        }
        (l < 0 || started.count(l) ? later : work[l]).push_back(i);
      }
      unsigned spare = 0;
      for (auto &w : work) divide(w.second, spare);
      // These may have to start again without the shared headers, and that shows soon.
      if (early)
        for (auto &w : work) std::stable_partition(w.second.begin(), w.second.end(), [](unsigned i) { return i < g.files.size() && g.files[i].redefines; });
      if (!tail.empty()) {
        divide(tail, spare);
        auto &files = work[layer];
        g.shared->gate[layer] = files.size() + 1;
        files.insert(files.end(), tail.begin(), tail.end());
      }
      rest = later;
      if (g.verbose) fprintf(stderr, "cwk: %.3f s: layer %d%s, %zu groups of files, %zu files wait\n", now() - began, layer, last ? ", the last" : "", work.size(), rest.size());
      start_compiling({work.begin(), work.end()}, false, parts);
      started.insert(work.begin(), work.end());
    }
    if (last) break;
    loaded();
  }
  for (auto &gate : g.shared->gate) gate = 0;
  if (started.empty()) return started;
  // A file that cannot use its shared headers starts again as soon as a layer with fewer of them is free.
  std::map<int, vector<unsigned>> again;
  for (int busy = 0; busy >= 0;) {
    busy = -1;
    for (int l = 0; l < int(g.layers.size()); ++l) {
      if (g.layers[l].compiling && answers(l, 0)) finish_compiling(l);
      if (g.layers[l].compiling) busy = l;
    }
    std::map<int, vector<unsigned>> work;
    std::erase_if(rest, [&](unsigned i) {
      int l = i < g.files.size() ? layer_for(g.files[i]) : -1;
      if (l < 0 || g.layers[l].compiling) return false;
      return work[l].push_back(i), true;
    });
    for (auto &[layer, files] : started)
      for (size_t k = layer ? files.size() : 0; k-- > 0;) {
        unsigned i = files[k];
        if (i >= g.files.size() || g.shared->state[i] != Unsafe) continue;
        File &f = g.files[i];
        f.avoid.insert(g.layers[layer].items.begin(), g.layers[layer].items.end());
        int l = layer_for(f);
        if (l >= layer || g.layers[l].compiling) continue;
        if (g.verbose) fprintf(stderr, "cwk: again at once, with fewer shared headers: %s\n", f.path.c_str());
        files.erase(files.begin() + k);
        work[l].push_back(i);
      }
    for (auto &[l, files] : work) again[l].insert(again[l].end(), files.begin(), files.end()), busy = l;
    if (!work.empty()) start_compiling({work.begin(), work.end()}, false, parts);
    if (busy >= 0) answers(busy, 5);
  }
  for (auto &[l, files] : again) started[l].insert(started[l].end(), files.begin(), files.end());
  return started;
}

static bool any_unconfirmed() {
  return std::any_of(g.files.begin(), g.files.end(), [](auto &f) { return f.built == Unconfirmed && (!f.part || f.part == File::Merged); });
}

static bool any_part() {
  return std::any_of(g.files.begin(), g.files.end(), [](auto &f) { return f.part == File::Made || f.part == File::Shares || f.part == File::Merged; });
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
    else if (any("--target=", "--sysroot=", "--gcc-toolchain=", "--gcc-install-dir=", "--gcc-triple=", "-B", "-m", "-static", "-stdlib=", "-rtlib=", "-unwindlib=",
                 "-fsanitize", "-fno-sanitize", "-fopenmp", "-fprofile", "-nostd", "-nodefaultlibs", "-nostartfiles") ||
             f == "-shared" || f == "-pie" || f == "-no-pie" || f == "-rdynamic" || f == "--coverage")
      chosen.push_back(g.flags[i]);
  }
  return chosen;
}

// A copy of the program may be running, so the new one replaces the file instead of its content.
static string new_program() { return g.out + ".new"; }

static vector<string> driver() {
  vector<string> cmd = {clang_driver(), g.windows ? "-fuse-ld=lld" : "-fuse-ld=mold", "-Qunused-arguments", "-pthread", "-o", new_program()}; // mold writes ELF only
  for (auto &f : target_flags()) cmd.push_back(f);
  if (g.c) cmd.insert(cmd.begin() + 1, "--driver-mode=gcc");
  return cmd;
}

// The driver of Clang takes a good part of the time that a small program needs to link. It always runs the linker in the
// same way, so the server asks once and then runs the linker itself.
static void learn_linker() {
  if (!g.linker.empty() || !g.linked || g.windows || g.list_only || g.once || getenv("CWK_DRIVER")) return;
  vector<string> cmd = driver();
  const string some = object(0), log = g.objdir + "/linker";
  cmd.insert(cmd.begin() + 1, "-###"), cmd.push_back(some);
  cmd.insert(cmd.end(), g.libraries.begin(), g.libraries.end());
  if (!wait_ok(run(cmd, log))) return;
  const string text = read_file(log);
  llvm::StringRef line = llvm::StringRef(text).rtrim();
  line = line.substr(line.rfind('\n') + 1);
  vector<string> found;
  unsigned objects = 0;
  for (size_t at = line.find('"'); at != llvm::StringRef::npos; at = line.find('"', at + 1)) {
    string arg;
    for (++at; at < line.size() && line[at] != '"'; ++at) arg += line[line[at] == '\\' && at + 1 < line.size() ? ++at : at];
    if (arg == some) arg.clear(), ++objects;
    found.push_back(arg);
  }
  if (objects == 1 && std::count(found.begin(), found.end(), "") == 1 && found.size() > 4 && llvm::StringRef(found[0]).ends_with("mold")) g.linker = found;
}

// mold takes about 0.2 ms to look at each argument, which is most of the time that a small program needs to link. So it gets
// the names of the objects in a linker script. The program is the same.
static void in_one_file(vector<string> &cmd, size_t first) {
  if (g.windows || cmd.size() < first + 8) return;
  const string path = g.objdir + "/objects.ld";
  string text = "INPUT(\n";
  size_t size = 0;
  for (size_t k = first; k < cmd.size(); ++k) {
    if (cmd[k].find_first_of("\"\n") != string::npos) return;
    text += '"' + cmd[k] + "\"\n";
    if (struct stat st; !stat(cmd[k].c_str(), &st)) size += st.st_size;
  }
  text += ")\n";
  if (!write_file(path, text.data(), text.size())) return;
  cmd.resize(first), cmd.push_back(path);
  g.few_threads = size < (32 << 20); // starting more takes longer than what they have to do
}

static bool link_program() {
  const string made = new_program();
  vector<string> cmd = driver();
  const size_t first = cmd.size();
  for (unsigned i = 0; i < g.files.size(); ++i)
    if (g.files[i].part == File::Made) cmd.push_back(object(i, ".old.o")), cmd.push_back(object(i, ".part.o"));
    else if (g.files[i].part == File::Shares) for (unsigned k = 0; k < g.files[i].shares; ++k) cmd.push_back(object(i, share_ext(k, ".o").c_str()));
    else cmd.push_back(object(i));
  for (auto &k : g.kept) cmd.insert(cmd.end(), k.second.begin(), k.second.end());
  if (g.list_only) {
    string list;
    for (size_t k = first; k < cmd.size(); ++k) list += cmd[k] + "\n";
    return write_file(made, list.data(), list.size()) && !rename(made.c_str(), g.out.c_str());
  }
  if (!g.c_part.empty()) {
    std::ifstream list(c_objects());
    for (string l; std::getline(list, l);) cmd.push_back(l);
  }
  g.few_threads = false;
  in_one_file(cmd, first);
  if (!g.linker.empty()) {
    vector<string> direct = g.linker;
    auto at = direct.erase(std::find(direct.begin(), direct.end(), ""));
    direct.insert(at, cmd.begin() + first, cmd.end());
    if (g.few_threads && g.jobs > 8) direct.insert(direct.begin() + 1, "--thread-count=8"); // the last one counts, so a flag of the user does
    if (wait_ok(run(direct, g.objdir + "/link.log"))) {
      if (const string warnings = any_part() || !g.kept.empty() ? "" : read_file(g.objdir + "/link.log"); !warnings.empty()) fputs(warnings.c_str(), stderr);
      return !rename(made.c_str(), g.out.c_str());
    }
    g.linker.clear(); // the driver may do it differently now, and its messages count
  }
  cmd.insert(cmd.end(), g.libraries.begin(), g.libraries.end());
  // If a program with parts of files does not link, whole files follow, and only their messages count.
  return wait_ok(run(cmd, any_part() || !g.kept.empty() ? g.objdir + "/link.log" : "")) && !rename(made.c_str(), g.out.c_str());
}

// The state on disk says what each object was made from, so that a new server compiles only what
// changed since the last one. It is absent while objects are being written.
static string state_file() { return g.objdir + "/state"; }

static void save_state() {
  std::unordered_map<string, unsigned> ids;
  string paths, files;
  for (unsigned i = 0; i < g.files.size(); ++i) {
    File &f = g.files[i];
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
    if (auto k = g.kept.find(i); k != g.kept.end())
      for (auto &path : k->second) files += "K " + path + "\n";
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
  if (to.empty() || g.once || !g.linked || !g.kept.empty() || std::any_of(g.files.begin(), g.files.end(), [](auto &f) { return f.built != Yes; })) return;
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
  bool lost = false;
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
    } else if (line[0] == 'K') {
      if (next) g.kept[next - 1].push_back(line.substr(2)), lost |= access(line.c_str() + 2, R_OK) != 0;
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
  if (!lost) return;
  // Nobody knows which functions are missing now.
  g.kept.clear(), g.learn.clear(), g.linked = false;
  for (auto &f : g.files) f.built = No;
}

// Reads which functions and variables an object defines and uses, and brings the claims in line with it.
static void read_symbols(unsigned i) {
  using Now = decltype(g)::Names::Now;
  if (g.objects.size() < g.files.size()) g.objects.resize(g.files.size());
  auto &object_of_i = g.objects[i];
  string inlined = read_file(object(i, ".in"));
  for (unsigned k = 0; k < g.files[i].shares && g.files[i].part == File::Shares; ++k) inlined += read_file(object(i, share_ext(k, ".in").c_str()));
  Now inside, defines, uses;
  for (llvm::StringRef rest = inlined, name; !rest.empty();) {
    std::tie(name, rest) = rest.split('\n');
    if (!name.empty() && (name.starts_with("_Z") || g.names_of.known(name))) inside.push_back({Claims::key(name), name});
  }
  for (auto &name : object_of_i.inlined.update(inside)) g.inlined[name].files.erase(i);
  for (auto &[mark, name] : inside) {
    auto &x = g.inlined[name.str()];
    if (x.names.empty()) g.names_of.names_in(name, x.names);
    x.files.insert(i), object_of_i.inlined.add(mark, name.str());
  }
  for (auto &name : std::exchange(object_of_i.cannot, {})) // other code may have them
    if (auto it = g.symbols.find(name); it != g.symbols.end()) {
      it->second.cannot.erase(i);
      if (it->second.files.empty()) g.orphans.insert(name);
    }

  enum : uint64_t { Local = 1, Shared = 2 }; // of a mark. Shared: a function of which the linker keeps one copy
  auto &shared = object_of_i.shared;
  shared.clear(), object_of_i.size = 0;
  auto add = [&](llvm::StringRef name, bool local, bool defined, bool one) {
    // Nobody claims a function with a C name, so each file has a copy. It counts here if a header can have it.
    const bool c = !name.starts_with("_Z");
    if (c && (!defined || name.starts_with("__clang_") || !(one || g.names_of.known(name)))) return;
    const uint64_t key = Claims::key(name);
    one &= !c;
    (defined ? defines : uses).push_back({(key & ~uint64_t(Local | Shared)) | (local ? Local : 0) | (one ? Shared : 0), name});
    if (defined && one) shared.push_back(key);
  };
  vector<std::unique_ptr<llvm::MemoryBuffer>> buffers;
  auto open = [&](const string &path) {
    auto buffer = llvm::MemoryBuffer::getFile(path, false, false);
    if (!buffer || (*buffer)->getBufferSize() < sizeof(llvm::ELF::Elf64_Ehdr)) return false;
    return buffers.push_back(std::move(*buffer)), true;
  };
  auto read = [&](llvm::StringRef data) {
    using namespace llvm::ELF;
    auto *head = reinterpret_cast<const Elf64_Ehdr *>(data.data());
    auto *sections = reinterpret_cast<const Elf64_Shdr *>(data.data() + head->e_shoff);
    for (unsigned n = 0; n < head->e_shnum; ++n) {
      if (sections[n].sh_type != SHT_SYMTAB) continue;
      const char *names = data.data() + sections[sections[n].sh_link].sh_offset;
      auto *symbols = reinterpret_cast<const Elf64_Sym *>(data.data() + sections[n].sh_offset);
      for (size_t k = 0; k < sections[n].sh_size / sizeof(Elf64_Sym); ++k) {
        const Elf64_Sym &y = symbols[k];
        add(names + y.st_name, y.getBinding() == STB_LOCAL, y.st_shndx != SHN_UNDEF, y.getBinding() == STB_WEAK && y.getType() == STT_FUNC);
      }
    }
  };
  if (open(object(i))) {
    object_of_i.size = buffers[0]->getBufferSize();
    if (g.windows) {
      if (auto o = coff::open(buffers[0]->getBuffer())) coff::each_symbol(*o, [&](const coff::Symbol &y) { add(y.name, y.local, y.defined, y.shared); });
    } else {
      read(buffers[0]->getBuffer());
      if (auto k = g.kept.find(i); k != g.kept.end())
        for (auto &path : k->second)
          if (open(path)) read(buffers.back()->getBuffer());
    }
  }
  std::sort(shared.begin(), shared.end());

  // Most of them are the same as before.
  const auto no_longer_defined = object_of_i.defines.update(defines), no_longer_used = object_of_i.uses.update(uses);
  for (auto &name : no_longer_defined) g.symbols[name].files.erase(i);
  for (auto &name : no_longer_used) g.symbols[name].users.erase(i);
  // A local symbol is no copy of one with the same name elsewhere.
  auto full_name = [&](uint64_t mark, llvm::StringRef name) { return mark & Local ? std::to_string(i) + " " + name.str() : name.str(); };
  for (auto &[mark, name] : uses) {
    const string key = full_name(mark, name);
    auto &symbol = g.symbols[key];
    symbol.users.insert(i), object_of_i.uses.add(mark, key);
    if (symbol.files.empty()) g.orphans.insert(key);
  }
  for (auto &[mark, name] : defines) {
    const string key = full_name(mark, name);
    auto &symbol = g.symbols[key];
    if (symbol.names.empty()) g.names_of.names_in(name, symbol.names);
    symbol.files.insert(i), object_of_i.defines.add(mark, key);
    if (mark & Shared) symbol.key = Claims::key(name);
  }
  for (uint64_t key : shared) g.claims.take(key, i, false, i);
  for (auto &name : no_longer_defined) {
    auto it = g.symbols.find(name);
    if (it == g.symbols.end()) continue;
    auto &y = it->second;
    if (auto *o = y.key ? g.claims.find(y.key, false) : nullptr; o && Claims::file(*o) == i + 1 && !std::binary_search(shared.begin(), shared.end(), y.key))
      g.claims.give(*o, y.files.empty() ? 0 : *y.files.begin() + 1);
    if (y.files.empty() && y.users.empty()) g.symbols.erase(it);
    else if (y.files.empty()) g.orphans.insert(name), g.lost[name] = i;
  }
  for (auto &name : no_longer_used) {
    auto it = g.symbols.find(name);
    if (it == g.symbols.end() || !it->second.files.empty()) continue;
    if (it->second.users.empty()) g.symbols.erase(it);
    else g.orphans.insert(name); // this file was perhaps to have it for the others
  }
  for (auto &name : std::exchange(object_of_i.asked, {}))
    if (auto it = g.symbols.find(name); it != g.symbols.end() && it->second.files.empty()) g.orphans.insert(name);
}

// The functions that no object has.
static void find_orphans() {
  for (auto &entry : g.symbols)
    if (entry.second.files.empty() && !entry.second.users.empty()) g.orphans.insert(entry.first().str());
}

// CWK_VERIFY=FILE: whether reading only the differences gave the same as reading everything. Adds the answer to FILE.
static void verify_symbols(const char *file) {
  if (!g.optimised || std::any_of(g.files.begin(), g.files.end(), [](auto &f) { return f.part == File::Shares; })) return;
  auto text = [] {
    std::map<string, string> all;
    auto numbers = [](const std::set<unsigned> &s) {
      string t;
      for (unsigned i : s) t += " " + std::to_string(i);
      return t;
    };
    for (auto &e : g.symbols)
      if (auto &y = e.second; !y.files.empty() || !y.users.empty()) all[e.first().str()] = "files" + numbers(y.files) + " users" + numbers(y.users);
    for (auto &[name, x] : g.inlined)
      if (!x.files.empty()) all["inlined " + name] = numbers(x.files);
    return all;
  };
  const auto now = text();
  auto symbols = std::exchange(g.symbols, {});
  auto inlined = std::exchange(g.inlined, {});
  auto objects = std::exchange(g.objects, {});
  auto orphans = g.orphans;
  auto lost = g.lost;
  for (unsigned i = 0; i < g.files.size(); ++i) read_symbols(i);
  size_t wrong = 0;
  const auto right = text();
  FILE *out = fopen(file, "a");
  if (!out) return;
  for (auto &[name, t] : right)
    if (auto it = now.find(name); (it == now.end() || it->second != t) && ++wrong < 9) fprintf(out, "WRONG symbol %s: %s, but had %s\n", name.c_str(), t.c_str(), it == now.end() ? "nothing" : it->second.c_str());
  for (auto &[name, t] : now)
    if (!right.count(name) && ++wrong < 9) fprintf(out, "WRONG symbol %s: nothing, but had %s\n", name.c_str(), t.c_str());
  fprintf(out, "%zu symbols, %zu wrong: %s\n", right.size(), wrong, g.objdir.c_str()), fclose(out);
  g.symbols = std::move(symbols), g.inlined = std::move(inlined), g.objects = std::move(objects), g.orphans = orphans, g.lost = lost;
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

// The objects of the files that compile again, for functions that they do not have afterwards.
constexpr std::pair<const char *, const char *> last_kinds[] = {{".o", ".was.o"}, {".why", ".was.why"}, {".bc", ".was.bc"}};
static void save_last_objects(const vector<unsigned> &files) {
  if (!g.optimised || g.windows || !g.symbols_known) return;
  for (unsigned i : files)
    if (i < g.files.size() && !g.last_objects.count(i)) {
      const File &f = g.files[i];
      g.last_objects[i] = {read_file(object(i, ".in")), f.part, f.fresh, f.base, f.cut};
      for (auto [kind, was] : last_kinds) unlink(object(i, was).c_str()), void(link(object(i, kind).c_str(), object(i, was).c_str()));
    }
}
static void drop_last_objects() {
  for (auto &l : std::exchange(g.last_objects, {}))
    for (auto [kind, was] : last_kinds) unlink(object(l.first, was).c_str());
}
// A compiler that was stopped may have claimed functions that files which did finish rely on, or a file has left a function
// to it. These files get their last objects back, which are as right as before, until every function has a file again.
static unsigned take_back(std::set<unsigned> finished) {
  const size_t had = finished.size();
  for (bool more = true; more;) {
    more = false;
    for (auto &name : vector<string>(g.orphans.begin(), g.orphans.end())) {
      auto it = g.symbols.find(name);
      if (it == g.symbols.end() || !it->second.files.empty() || it->second.users.empty() || !g.claims.find(Claims::key(name), false)) continue;
      auto was = g.lost.find(name);
      const std::set<unsigned> last = {was == g.lost.end() ? ~0u : was->second}, users(it->second.users.begin(), it->second.users.end());
      for (unsigned i : was != g.lost.end() && finished.count(was->second) ? last : users) {
        if (!finished.erase(i)) continue;
        auto &l = g.last_objects[i];
        if (rename(object(i, ".was.o").c_str(), object(i).c_str())) continue;
        unlink(object(i, ".add").c_str());
        for (auto [kind, was] : last_kinds) // the code and the notes go with the object
          if (string(kind) != ".o" && rename(object(i, was).c_str(), object(i, kind).c_str())) unlink(object(i, kind).c_str());
        if (l.inlined.empty()) unlink(object(i, ".in").c_str());
        else write_file(object(i, ".in"), l.inlined.data(), l.inlined.size());
        File &f = g.files[i];
        f.built = Unconfirmed, f.part = l.part, f.fresh = l.fresh, f.base = l.base, f.cut = l.cut;
        read_symbols(i), more = true;
      }
    }
  }
  return had - finished.size();
}

// Finds the functions of an object that have something inside that the edit reaches. Returns false if it can be any of them.
static bool out_of_date(unsigned i, const string &inlined, std::set<string> &found) {
  auto reached = [](llvm::StringRef name) {
    vector<NameIndex::Id> names;
    g.names_of.names_in(name, names);
    return g.reach.contains(names);
  };
  if (g.reach.vague) return false;
  const string data = read_file(object(i, ".was.o")), text = read_file(object(i, ".was.why"));
  auto [key, rest] = llvm::StringRef(text).split('\n');
  changed::Notes notes;
  if (text.empty() || !key.starts_with(std::to_string(llvm::xxh3_64bits(data)) + " ") || !notes.add(rest)) {
    for (llvm::StringRef all = inlined, name; !all.empty();)
      if (std::tie(name, all) = all.split('\n'); reached(name)) return false;
    return true;
  }
  vector<unsigned> todo;
  for (unsigned n = 0; n < notes.names.size(); ++n) {
    if (!reached(notes.names[n])) continue;
    if (notes.entries[n].flags || !notes.entries[n].unused.empty()) return false;
    todo.push_back(n);
  }
  for (llvm::DenseSet<unsigned> seen(todo.begin(), todo.end()); !todo.empty();) {
    const unsigned n = todo.back();
    todo.pop_back(), found.insert(notes.names[n].str());
    for (unsigned f : notes.entries[n].inside_of)
      if (seen.insert(f).second) todo.push_back(f);
  }
  return true;
}
// Functions that a file no longer has, and that others need, can come from its last object (keep.h).
static void keep_lost() {
  std::map<unsigned, std::set<string>> all;
  for (auto &name : g.orphans) {
    auto was = g.lost.find(name);
    auto it = g.symbols.find(name);
    if (was == g.lost.end() || it == g.symbols.end() || !it->second.files.empty()) continue;
    auto *owner = g.claims.find(Claims::key(name), false);
    if (!owner || !(*owner & Claims::common)) continue;
    if (g.blunt || g.reach.contains(it->second.names)) { // it may have changed
      if (g.verbose) fprintf(stderr, "cwk: %s may have changed, blunt %d\n", name.c_str(), int(g.blunt));
      continue;
    }
    all[was->second].insert(name);
  }
  g.lost.clear();
  static unsigned made = 0;
  for (auto &[i, names] : all) {
    string out, path;
    std::set<string> old;
    const bool known = out_of_date(i, g.last_objects[i].inlined, old);
    if (g.verbose && getenv("CWK_WHY"))
      for (auto &name : names) {
        auto *o = g.claims.find(Claims::key(name), false);
        fprintf(stderr, "cwk: %s was in %u, claimed by %d%s, %s\n", name.c_str(), i, o ? int(Claims::file(*o)) - 1 : -2, o && *o & Claims::wanted ? ", wanted" : "", !known ? "may be old" : old.count(name) ? "is old" : "stays");
      }
    if (!known) continue;
    std::erase_if(names, [&](auto &name) { return old.count(name); });
    if (names.empty()) continue;
    while (path.empty() || !access(path.c_str(), F_OK)) path = object(i, (".keep" + std::to_string(made++) + ".o").c_str());
    auto elsewhere = [](llvm::StringRef name) {
      auto it = g.symbols.find(name);
      return it != g.symbols.end() && !it->second.files.empty();
    };
    bool ok = keep::extract(read_file(object(i, ".was.o")), names, elsewhere, out) && write_file(path, out.data(), out.size());
    if (g.verbose) fprintf(stderr, "cwk: %zu functions %s from the last object: %s\n", names.size(), ok ? "stay" : "cannot stay", g.files[i].path.c_str());
    if (!ok) continue;
    g.linked = false;
    string &inside = g.inlined_in_kept[path] = g.last_objects[i].inlined;
    for (auto &name : names) inside += name + "\n";
    g.kept[i].push_back(path);
    read_symbols(i);
  }
}
static void drop_kept() {
  g.inlined_in_kept.clear();
  for (auto &[i, paths] : std::exchange(g.kept, {})) {
    for (auto &p : paths) unlink(p.c_str());
    read_symbols(i), g.linked = false;
  }
}
// The same for those that may have an old copy of a changed function inside.
static void drop_kept(const NameIndex::Reach &reach) {
  auto old = [&](const string &path) {
    auto it = g.inlined_in_kept.find(path);
    if (it == g.inlined_in_kept.end() || reach.vague) return true;
    for (llvm::StringRef rest = it->second, name; !rest.empty();) {
      std::tie(name, rest) = rest.split('\n');
      vector<NameIndex::Id> names;
      g.names_of.names_in(name, names);
      if (reach.contains(names)) return true;
    }
    return false;
  };
  vector<unsigned> less;
  for (auto &[i, paths] : g.kept)
    if (std::erase_if(paths, [&](auto &p) { return old(p) && (g.inlined_in_kept.erase(p), unlink(p.c_str()), true); })) less.push_back(i);
  std::erase_if(g.kept, [](auto &k) { return k.second.empty(); });
  for (unsigned i : less) read_symbols(i), g.linked = false;
}

// A file may no longer have a function that others only declare. Gives each such function to a file that
// uses it, and returns the files to compile for that.
static std::map<unsigned, std::set<string>> asked_to_have; // what each file has to define from now on, also in N.want
static void has_all(unsigned i) {
  if (asked_to_have.erase(i)) unlink(object(i, ".want").c_str());
}
static vector<unsigned> replace_missing() {
  vector<unsigned> chosen;
  for (auto &name : g.orphans) {
    auto it = g.symbols.find(name);
    if (it == g.symbols.end() || !it->second.files.empty()) continue;
    auto *owner = g.claims.find(Claims::key(name), false);
    if (!owner) continue; // it comes from a library
    auto &y = it->second;
    if (unsigned o = Claims::file(*owner); o && y.users.count(o - 1)) {
      if (g.files[o - 1].built == No) { // it compiles soon
        g.objects[o - 1].asked.push_back(name);
        continue;
      }
      y.cannot.insert(o - 1), g.objects[o - 1].cannot.push_back(name); // it had its chance
    }
    int best = -1;
    auto cost = [&](unsigned i) { return std::find(chosen.begin(), chosen.end(), i) != chosen.end() ? 0 : g.objects[i].size; };
    for (unsigned i : y.users)
      if (!y.cannot.count(i) && (best < 0 || cost(i) < cost(best))) best = i;
    if (best < 0) { // the linker reports it
      if (g.verbose) fprintf(stderr, "cwk: no file can have %s: last owner %u, %zu users, %zu cannot\n", name.c_str(), Claims::file(*owner), y.users.size(), y.cannot.size());
      continue;
    }
    if (cost(best)) chosen.push_back(best);
    g.claims.give(*owner, best + 1);
    asked_to_have[best].insert(name), g.objects[best].asked.push_back(name);
    if (g.verbose) {
      auto was = g.lost.find(name);
      fprintf(stderr, "cwk: %s now comes from %s%s%s\n", name.c_str(), g.files[best].path.c_str(), was == g.lost.end() ? "" : ", was in ", was == g.lost.end() ? "" : g.files[was->second].path.c_str());
    }
  }
  g.orphans.clear();
  for (unsigned i : chosen) {
    string text;
    for (auto &name : asked_to_have[i]) text += name + "\n";
    write_file(object(i, ".want"), text.data(), text.size());
  }
  for (unsigned i : chosen) g.files[i].built = No, Parts::forget(i); // a part that stays would not have the function
  return chosen;
}

// Takes functions out of an object, so that the linker uses the copy in another one. The object itself is
// out of date and compiles again later.
static bool remove_from_object(unsigned i, const std::set<string> &names) {
  using namespace llvm::ELF;
  string data = read_file(object(i)), notes = g.optimised ? read_file(object(i, ".why")) : "";
  const string was = std::to_string(llvm::xxh3_64bits(data)) + " ";
  auto replace = [&] {
    string made = object(i, ".new");
    if (llvm::StringRef(notes).starts_with(was)) {
      notes = std::to_string(llvm::xxh3_64bits(data)) + " " + notes.substr(was.size());
      write_file(object(i, ".why"), notes.data(), notes.size());
    }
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
  auto current = [](unsigned i) { return g.files[i].built == Yes || (g.files[i].built == Unconfirmed && g.files[i].fresh); };
  for (auto &[name, i] : std::exchange(g.given, {})) {
    if (g.files[i].built == No) g.given[name] = i; // not compiled yet
    else if (auto it = g.symbols.find(name); it != g.symbols.end() && !it->second.files.count(i)) it->second.cannot.insert(i), g.objects[i].cannot.push_back(name);
  }
  if (!any_unconfirmed()) return;
  std::map<unsigned, std::set<string>> old;
  auto cost = [](unsigned i) { return g.files[i].built == No ? 0 : g.objects[i].size; };
  for (auto &entry : g.symbols) {
    auto &y = entry.second;
    if (std::none_of(y.files.begin(), y.files.end(), [&](unsigned i) { return g.files[i].built == Unconfirmed && !current(i); })) continue;
    if (!g.reach.contains(y.names)) continue;
    auto *owner = y.key ? g.claims.find(y.key, false) : nullptr;
    int best = -1;
    for (unsigned i : y.files) // one that is up to date, or the smallest
      if (best < 0 || current(i) || (!current(best) && cost(i) < cost(best))) best = i;
    if (owner && *owner & Claims::common && !current(best))
      for (unsigned i : y.users)
        if (!y.cannot.count(i) && cost(i) < cost(best)) best = i;
    if (owner) g.claims.give(*owner, best + 1);
    if (!y.files.count(best)) g.given[entry.first().str()] = best;
    for (unsigned i : y.files) // the linker keeps the first copy
      if (int(i) < best && g.files[i].built == Unconfirmed && !current(i)) old[i].insert(entry.first().str());
    if (g.files[best].built == No || (current(best) && y.files.count(best))) continue;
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
  if (g.optimised ? std::all_of(g.files.begin(), g.files.end(), [](auto &f) { return f.built == Yes; }) : !any_unconfirmed()) g.reach = {};
  NameIndex::Reach reach;
  for (auto &c : changed)
    if (g.exact || (g.optimised && llvm::StringRef(c).contains("/include/c++/")) || !g.names_of.change(c, read_file(c), reach)) {
      blunt.insert(c);
      if (g.verbose) fprintf(stderr, "cwk: everyone: %s: %s\n", c.c_str(), g.names_of.why.c_str());
    }
  // A header that some file uses without any of the changed ones does not depend on them.
  vector<const File *> without;
  for (auto &f : g.files)
    if (!f.deps.empty() && !changed.count(f.path) && std::none_of(changed.begin(), changed.end(), [&](auto &c) { return f.deps.count(c); })) without.push_back(&f);
  std::unordered_map<string, bool> known;
  auto apart = [&](const string &header) {
    auto [it, fresh] = known.try_emplace(header, false);
    if (fresh) it->second = std::any_of(without.begin(), without.end(), [&](auto *f) { return f->deps.count(header); });
    return it->second;
  };
  if (blunt.size() < changed.size() && !g.names_of.spread(reach, apart)) {
    if (g.verbose) fprintf(stderr, "cwk: everyone: %s\n", g.names_of.why.c_str());
    blunt = changed;
  }
  if (g.verbose && !changed.empty() && blunt.size() < changed.size())
    fprintf(stderr, "cwk: dirty: %s\ncwk: touched: %s\n", g.names_of.describe(reach.dirty).c_str(), g.names_of.describe(reach.touched).c_str());
  // A macro can stand for the name of a class. Then no function has it in its name, and any class will do.
  for (auto it = reach.classes.begin(); it != reach.classes.end();) {
    auto both = [&](const vector<NameIndex::Id> &names) {
      return std::find(names.begin(), names.end(), it->first) != names.end() && std::any_of(names.begin(), names.end(), [&](auto id) { return it->second.count(id); });
    };
    const bool found = std::any_of(g.symbols.begin(), g.symbols.end(), [&](auto &y) { return both(y.second.names); }) ||
                       std::any_of(g.inlined.begin(), g.inlined.end(), [&](auto &x) { return both(x.second.names); });
    it = found ? std::next(it) : reach.classes.erase(it);
  }
  g.reach.add(reach);
  if (g.optimised) {
    const string text = g.names_of.list(g.reach), path = g.objdir + "/touched";
    if (text.empty()) unlink(path.c_str());
    else write_file(path, text.data(), text.size());
  }
  vector<unsigned> todo;
  unsigned later = 0;
  // With a change of a header, nothing is left of what the files had.
  bool header = std::any_of(changed.begin(), changed.end(), [](auto &c) {
    return std::none_of(g.files.begin(), g.files.end(), [&](auto &f) { return f.path == c; }) || std::any_of(g.files.begin(), g.files.end(), [&](auto &f) { return f.path != c && f.deps.count(c); });
  });
  for (unsigned i = 0; i < g.files.size(); ++i) {
    File &f = g.files[i];
    // More than bodies of functions changed, and the kept code of the file does not have it.
    if (g.optimised && std::any_of(changed.begin(), changed.end(), [&](auto &c) { return c != f.path && f.deps.count(c) && (blunt.count(c) || !reach.dirty.empty() || reach.vague); })) unlink(object(i, ".bc").c_str());
    if (header) {
      if (std::any_of(changed.begin(), changed.end(), [&](auto &c) { return c != f.path && f.deps.count(c); })) f.base = f.fresh = false;
      if (f.part != File::Merged && std::exchange(f.part, File::None)) f.built = No, g.linked = false; // a merged object is complete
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
      if (x.files.empty() || !g.reach.contains(x.names)) continue;
      for (unsigned i : x.files)
        if (g.files[i].built == Unconfirmed && !g.files[i].fresh) g.files[i].built = No, todo.push_back(i);
    }
  refresh_functions(todo);
  for (auto &f : g.files) later += f.built == Unconfirmed;
  if (g.verbose && later) fprintf(stderr, "cwk: %u files wait until after the answer\n", later);
  // If only function bodies changed, the layers can wait until after the answer.
  static const bool may_swap = !getenv("CWK_NO_SWAP");
  g.reading.clear(), g.shared->lines_moved = false;
  const bool sure = std::none_of(g.layers.begin(), g.layers.end(), [&](auto &l) { return std::any_of(changed.begin(), changed.end(), [&](auto &c) { return l.unsure.count(c); }); });
  if (may_swap && sure && !g.windows && !g.c && blunt.empty() && reach.dirty.empty() && !reach.vague) {
    string text;
    for (auto &c : changed)
      if (std::any_of(g.layers.begin(), g.layers.end(), [&](auto &l) { return l.headers.count(c); })) g.swapped.insert(c), text += c + "\n";
    write_file(g.objdir + "/swapped", text.data(), text.size());
    if (g.verbose && !text.empty()) fprintf(stderr, "cwk: %zu headers with new function bodies\n", g.swapped.size());
    g.shared->swapped = !g.swapped.empty();
  } else if (!changed.empty()) {
    replace_layers(changed);
  }
  auto is_header = [](auto &c) { return std::none_of(g.files.begin(), g.files.end(), [&](auto &f) { return f.path == c; }); };
  g.blunt = std::any_of(blunt.begin(), blunt.end(), is_header);
  if (g.blunt || (!reach.dirty.empty() && std::any_of(changed.begin(), changed.end(), is_header))) drop_kept();
  else if (!reach.touched.empty()) drop_kept(reach);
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
      static const std::set<llvm::StringRef> kinds = {"h", "hh", "hpp", "hxx", "inl", "ipp", "tpp", "tcc", "txx"};
      if (kinds.count(ext) && current(p, text)) g.names_of.set_header(p, text);
    }
  }
}

// Reads what the last build learned about dependencies. This happens after the answer.
static void learn_dependencies() {
  // Every path has a number, as there are many files and each depends on hundreds of others.
  std::unordered_map<string, unsigned> number;
  vector<const string *> paths;
  auto number_of = [&](const string &p) {
    auto [i, added] = number.try_emplace(p, paths.size());
    if (added) paths.push_back(&i->first);
    return i->second;
  };
  vector<std::pair<unsigned, vector<unsigned>>> files; // and what each depends on
  for (unsigned i : g.compiled) {
    File &f = g.files[i];
    if (f.built != Yes && f.part != File::Shares) continue;
    string text;
    if (f.part != File::Shares) text = read_file(object(i, ".d"));
    else for (unsigned k = 0; k < f.shares; ++k) text += read_file(object(i, share_ext(k, ".d").c_str()));
    files.push_back({i, {}});
    std::istringstream in(text);
    for (string p; std::getline(in, p);) files.back().second.push_back(number_of(p));
  }
  vector<vector<unsigned>> leads; // `paths` grows until it has everything that one of them leads to
  for (size_t k = 0; k < paths.size(); ++k) {
    vector<unsigned> next;
    if (auto it = g.graph.find(*paths[k]); it != g.graph.end())
      for (auto &to : it->second) next.push_back(number_of(to));
    leads.push_back(std::move(next));
  }
  vector<unsigned> order(paths.size()), rank(paths.size()), seen(paths.size());
  for (unsigned k = 0; k < order.size(); ++k) order[k] = k;
  std::sort(order.begin(), order.end(), [&](unsigned a, unsigned b) { return *paths[a] < *paths[b]; });
  for (unsigned k = 0; k < order.size(); ++k) rank[order[k]] = k;
  unsigned turn = 0;
  for (auto &[i, all] : files) {
    ++turn;
    llvm::erase_if(all, [&](unsigned n) { return std::exchange(seen[n], turn) == turn; });
    for (size_t k = 0; k < all.size(); ++k)
      for (unsigned to : leads[all[k]])
        if (std::exchange(seen[to], turn) != turn) all.push_back(to);
    for (auto &n : all) n = rank[n];
    std::sort(all.begin(), all.end());
    auto &deps = g.files[i].deps;
    deps.clear();
    for (unsigned k : all) deps.insert(deps.end(), *paths[order[k]]);
    deps.insert(g.files[i].path);
  }
  auto note_time = [](const string &p) {
    if (g.stamps.count(p)) return;
    Stamp s = stamp(p);
    g.stamps[p] = s.time < g.began ? s : Stamp{}; // written during this build: look again next time
  };
  for (auto &f : files) note_time(g.files[f.first].path);
  for (auto *p : paths) note_time(*p);
  g.learn.insert(g.learn.end(), g.compiled.begin(), g.compiled.end());
  g.compiled.clear();
  if (g.once) return g.learn.clear(); // the rest does not outlive the server
  learn_names();
  for (unsigned i : g.learn)
    if (g.files[i].built == Yes) read_symbols(i);
  g.learn.clear();
  for (auto &[path, s] : g.stamps)
    if (!s.text && stamp(path) == s) s.text = text_hash(path);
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

// With few files for each thread, the largest file decides when the build ends.
constexpr unsigned largest_part = 15000;
// These files compile next.
static void new_round(size_t files, bool spare) {
  g.shared->part_size = std::clamp<size_t>(files * largest_part / (g.jobs * 8), 4000, largest_part), g.shared->spare = spare;
  g.shared->files = files, g.shared->costed = 0, g.shared->costs = 0;
}

static void finish_updating() {
  if (const pid_t p = std::exchange(g.updating, 0); p > 0)
    while (waitpid(p, nullptr, 0) < 0 && errno == EINTR) {}
}

static int build() {
  finish_updating();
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
  const bool first_build = !g.symbols_known;
  if (g.optimised && !g.windows && first_build && !todo.empty() && todo.size() < g.files.size()) {
    // The first build of this process. The files that stay may need functions that the others no longer have afterwards.
    for (unsigned i = 0; i < g.files.size(); ++i) read_symbols(i);
    find_orphans();
    g.symbols_known = g.stale_claims = true;
    note("read the objects", t);
  }
  if (first_build && g.optimised) // the last server knew which functions of headers changed since
    for (unsigned i : todo) unlink(object(i, ".bc").c_str()), unlink(object(i, ".add").c_str()), unlink(object(i, ".want").c_str());
  if (first_build && !todo.empty()) drop_kept(); // it is not known whether the functions in them are still right
  drop_stale_claims();
  vector<unsigned> rest = todo, unread = todo;
  if (g.symbols_known) // a background compiler that was stopped may have left some out
    for (unsigned i : replace_missing())
      if (std::find(rest.begin(), rest.end(), i) == rest.end()) rest.push_back(i), todo.push_back(i), unread.push_back(i);
  struct LastObjects {
    ~LastObjects() { drop_last_objects(); }
  } last_objects;
  g.lost.clear();
  if (g.optimised && g.symbols_known) g.claims.leave(rest); // else nobody knows what the others need
  save_last_objects(rest);
  // Files of which nothing but functions changed, perhaps.
  static const bool parts = !getenv("CWK_WHOLE") && !g.c && !g.windows; // part.h changes ELF objects of C++
  auto &trying = g.trying;
  trying.clear();
  if (parts && (g.optimised || (!any_unconfirmed() && rest.size() <= 8)))
    for (unsigned i : rest)
      if ((g.optimised || (g.files[i].base && layer_for(g.files[i]) > 0)) && !access(object(i, ".text").c_str(), R_OK) && !access(object(i, g.optimised ? ".bc" : ".o").c_str(), R_OK)) trying.insert(i);
  // The kept code gives the same object again, unless the compiler knows which functions are missing.
  auto alone = [&](unsigned i) { return parts && g.optimised && !access(object(i, ".text").c_str(), R_OK) && !access(object(i, ".bc").c_str(), R_OK) && !access(object(i, ".why").c_str(), R_OK); };
  for (auto &[i, names] : asked_to_have) // also those of a background compiler that was stopped
    if (!alone(i)) trying.erase(i);
  std::map<int, vector<unsigned>> first; // files that are compiled already, by layer
  if (todo.size() > g.jobs) {
    new_round(rest.size(), false);
    first = compile_while_loading(rest, trying);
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
  auto compile_rest = [&] {
    bool retry_whole = false;
    for (int round = 0; !rest.empty() || !first.empty(); ++round) {
      std::map<int, vector<unsigned>> by_layer = std::exchange(first, {});
      double r = by_layer.empty() ? now() : t;
      if (by_layer.empty()) {
        save_last_objects(rest);
        new_round(rest.size(), rest.size() * 2 <= g.jobs);
        for (unsigned i : rest) {
          const File &f = g.files[file_of(i)];
          int layer = layer_for(f);
          // A single file can acquire new layers while idle. Try them for a patch,
          // but if it needs a full compile, prefer the layer that worked before.
          if (retry_whole && f.proven == g.generation) layer = std::min(layer, f.proven_layer);
          by_layer[layer].push_back(i);
        }
        retry_whole = false;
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
      vector<unsigned> again = rest, stale;
      for (auto &[layer, some] : by_layer)
        for (unsigned i : some) {
          File &f = g.files[i];
          char s = g.shared->state[i];
          if (s == Done || s == Same || s == Kept) has_all(i);
          if (s == Stale) {
            stale.push_back(i), again.push_back(i);
            if (g.verbose) fprintf(stderr, "cwk: again: %s\n%s", f.path.c_str(), messages(i, shared.count(i)).c_str());
            continue;
          } else if (trying.count(i) && (s == Kept || s == Same || (s == Done && !g.optimised))) {
            if (s != Same || f.part == File::Made) g.linked = false;
            f.built = Unconfirmed, f.part = g.optimised ? File::Merged : s == Done ? File::Made : File::Comments; // line numbers can be old
            f.fresh = g.optimised;
            f.proven = g.generation, f.proven_layer = layer;
          } else if (s == Whole) {
            retry_whole = trying.erase(i) && g.files.size() == 1;
            if (g.verbose) fprintf(stderr, "cwk: again, the whole file: %s\n%s", f.path.c_str(), messages(i, shared.count(i)).c_str());
            again.push_back(i);
            continue;
          } else if (s == Done && shared.count(i)) {
            f.built = Unconfirmed, f.part = File::Shares, f.base = false, f.fresh = true, g.linked = false;
            f.proven = g.generation, f.proven_layer = layer;
          } else if (s == Done || s == Same) {
            const bool old_lines = !g.swapped.empty() && g.shared->lines_moved && layer > 0;
            f.built = old_lines ? Unconfirmed : Yes, f.fresh = old_lines, f.proven = g.generation, f.proven_layer = layer, f.base = true;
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
            if (g.verbose) {
              string why = s == Unsafe ? "it defines a macro that they use" : messages(i, shared.count(i));
              if (size_t e = why.find("error: "); e != string::npos) why = why.substr(why.rfind('\n', e) + 1);
              fprintf(stderr, "cwk: again, with fewer shared headers: %s: %s\n", f.path.c_str(), why.substr(0, why.find('\n')).c_str());
            }
            continue;
          } else {
            ok = false;
            if (auto it = avoided.find(i); it != avoided.end()) f.avoid = it->second; // it was not to blame
          }
          if (string log = messages(i, shared.count(i)); !log.empty()) fwrite(log.data(), 1, log.size(), stderr);
        }
      rest = again;
      if (!g.swapped.empty() && rest.size() > 2) { // the new headers after all
        read_swapped();
        new_round(rest.size(), false);
        first = compile_while_loading(rest, trying);
        continue;
      }
      for (unsigned i : stale) trying.erase(i), g.reading.insert(i);
      if (rest.empty() && ok && g.symbols_known) {
        const double began_reading = now();
        // A new object may no longer have a function that others need.
        for (unsigned i : unread)
          if ((!trying.count(i) || g.optimised) && g.files[i].part != File::Shares) read_symbols(i);
        unread.clear();
        if (static const char *verify = getenv("CWK_VERIFY"); verify && *verify == '/') verify_symbols(verify);
        refresh_functions(rest);
        keep_lost();
        for (unsigned i : replace_missing()) {
          if (alone(i)) trying.insert(i);
          else trying.erase(i);
          if (std::find(rest.begin(), rest.end(), i) == rest.end()) rest.push_back(i);
        }
        note("symbols", began_reading);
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
  if (!g.linked && !g.kept.empty()) {
    drop_kept();
    unread.clear();
    find_orphans();
    rest = replace_missing();
    for (unsigned i : rest) trying.erase(i);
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
    find_orphans();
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

// Puts the new functions of the last build into the kept code of their files.
static void update_kept_code() {
  const std::set<unsigned> all(g.compiled.begin(), g.compiled.end());
  vector<unsigned> files;
  for (unsigned i : all)
    if (i < g.files.size() && !access(object(i, ".add").c_str(), F_OK)) files.push_back(i);
  if (files.empty() || g.once) return;
  finish_updating();
  auto *next = static_cast<std::atomic<unsigned> *>(mmap(nullptr, sizeof(unsigned), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  if (next == MAP_FAILED) return;
  fflush(nullptr);
  if ((g.updating = fork())) return void(munmap(next, sizeof(unsigned)));
  prctl(PR_SET_PDEATHSIG, SIGKILL);
  for (unsigned k = 1; k < std::min<size_t>(g.jobs, files.size()); ++k)
    if (!fork()) {
      prctl(PR_SET_PDEATHSIG, SIGKILL);
      break;
    }
  for (unsigned k; (k = next->fetch_add(1)) < files.size();) {
    const string path = object(files[k], ".bc"), edit = object(files[k], ".add"), made = object(files[k], ".new.bc");
    const string code = stored::update(read_file(path), read_file(edit));
    if (code.empty() || !write_file(made, code.data(), code.size()) || rename(made.c_str(), path.c_str())) unlink(path.c_str()), unlink(made.c_str());
    unlink(edit.c_str());
  }
  while (wait(nullptr) > 0 || errno == EINTR) {}
  _exit(0);
}

static void start_confirming() {
  finish_updating();
  std::map<int, vector<unsigned>> by_layer;
  for (unsigned i = 0; i < g.files.size(); ++i)
    if (g.files[i].built == Unconfirmed) by_layer[layer_for(g.files[i])].push_back(i);
  if (by_layer.empty()) return;
  g.confirming.assign(by_layer.begin(), by_layer.end());
  for (auto &w : by_layer) g.confirming_layers.insert(w.first);
  g.began = clock_ns(), g.backed_up = false;
  new_round(g.files.size(), false), g.shared->part_size = largest_part;
  g.lost.clear();
  for (auto &w : by_layer) save_last_objects(w.second);
  start_compiling(g.confirming, true);
}

static void end_confirming(bool link) {
  unsigned confirmed = 0, differ = 0, cut = 0, back = 0;
  std::set<unsigned> finished; // those that can have their last object back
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
      if (done) has_all(i);
      f.built = done ? Yes : No; // a file that failed compiles again with the next call, which can report it
      confirmed += done, differ += s == Done && !f.cut, cut += f.cut;
      if (done && g.last_objects.count(i) && f.part != File::Shares) finished.insert(i);
      f.cut &= !done;
      if (done) f.proven = g.generation, f.proven_layer = layer, g.compiled.push_back(i);
      if (s != Same || f.part) g.linked = false;
      for (unsigned k = 0; k < f.shares && f.part == File::Shares; ++k)
        for (const char *ext : {".o", ".d", ".in", ".log"}) unlink(object(i, share_ext(k, ext).c_str()).c_str());
      f.part = File::None, f.base = done;
    }
  g.confirming.clear();
  learn_dependencies();
  if (!link) confirmed -= back = take_back(finished);
  drop_last_objects();
  std::ofstream log(g.objdir + "/confirm.log", std::ios::app);
  if (getenv("CWK_WHY"))
    for (auto &name : g.orphans)
      if (auto it = g.symbols.find(name); it != g.symbols.end() && it->second.files.empty())
        if (auto *o = g.claims.find(Claims::key(name), false)) {
          log << "no file has " << name << ", claimed by " << Claims::file(*o) - 1 << (*o & Claims::wanted ? " wanted" : "") << (*o & Claims::large ? " large" : "") << ", lost by "
              << (g.lost.count(name) ? int(g.lost[name]) : -1) << ", used by";
          for (unsigned i : it->second.users) log << " " << i;
          log << "\n";
        }
  if (link)
    for (unsigned i : replace_missing()) g.files[i].built = Unconfirmed, g.needed.insert(i); // compiles right after this
  unsigned left = std::count_if(g.files.begin(), g.files.end(), [](auto &f) { return f.built == Unconfirmed; });
  bool all = std::all_of(g.files.begin(), g.files.end(), [](auto &f) { return f.built == Yes; });
  bool failed = false;
  if (link && !g.linked && all) {
    failed = !link_program();
    if (!failed) g.linked = true, g.program = stamp(g.out);
  }
  log << (link ? "" : "cancelled: ") << confirmed << " files compiled after the answer, " << differ << " objects changed, " << cut << " had old functions taken out" << (back ? ", " + std::to_string(back) + " have their last object back" : "") << (failed ? ", LINK FAILED" : "");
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
  read_swapped();
  learn_linker();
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
    if (!code && !g.gcov.empty()) {
      string report;
      std::ofstream profile;
      if (measure_gcov) profile.open(g.objdir + "/worker-times");
      for (unsigned i = 0; i < g.files.size(); ++i) {
        auto &t = g.times[i];
        if (measure_gcov)
          profile << t.user << "\t" << t.kernel << "\t" << t.end - t.start << "\t" << t.front << "\t"
                  << t.templates << "\t" << t.ir << "\t" << t.attempt << "\t" << t.llvm_backend << "\t"
                  << t.write << "\t" << (t.tpde ? "" : t.rejection) << "\n";
        report += string(t.tpde ? "tpde" : "llvm") + " " + std::to_string(t.layer) + "\n";
      }
      if (!write_file(g.objdir + "/backends", report.data(), report.size())) code = 1;
    }
    reply(code);
    g.idle = true;
    update_kept_code();
    if (!g.once) load_next();
    learn_dependencies();
    if (g.unsaved) save_state(), back_up();
  } while (!g.once && next_call());
  finish_updating();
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
  string gcov_outputs;
  int i = 1;
  for (; i < argc && string(argv[i]) != "--"; ++i) {
    string a = argv[i];
    auto value = [&] { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "-j") g.jobs = std::clamp(atoi(value()), 1, max_jobs);
    else if (a == "-o") g.out = value();
    else if (a == "-objdir") g.objdir = value();
    else if (a == "-gcov-outputs") {
      gcov_outputs = value();
      if (gcov_outputs.empty()) return fprintf(stderr, "cwk: missing gcov manifest\n"), 2;
    }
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
      if (a.starts_with("-O")) g.optimised = a != "-O0";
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
  if (!gcov_outputs.empty()) {
    if (!g.once || !g.list_only || g.optimised || !g.c_part.empty() || !llvm::is_contained(g.flags, "--coverage"))
      return fprintf(stderr, "cwk: -gcov-outputs requires -once -objects, one language and -O0 --coverage\n"), 2;
    for (const auto &flag : g.flags)
      if (flag.starts_with("-M") || flag.find("-coverage-notes-file") != string::npos || flag.find("-coverage-data-file") != string::npos)
        return fprintf(stderr, "cwk: conflicting gcov batch flag %s\n", flag.c_str()), 2;
    std::ifstream in(gcov_outputs);
    Paths seen;
    for (string stem; std::getline(in, stem);) {
      if (!llvm::sys::path::is_absolute(stem) || !seen.insert(stem).second)
        return fprintf(stderr, "cwk: expected distinct absolute gcov output stems\n"), 2;
      g.gcov.push_back(stem);
    }
    if (!in.eof() || g.gcov.size() != g.files.size())
      return fprintf(stderr, "cwk: expected one gcov output stem per source in %s\n", gcov_outputs.c_str()), 2;
    // gcno files are not part of the incremental server's object cache.
    unlink(state_file().c_str());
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
    if (stop || code != restart) fflush(nullptr), _exit(code); // nothing to clean up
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
