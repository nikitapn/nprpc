// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>
#include <expected>

#include "source_location.hpp"

namespace npidl {

constexpr int fundamental_type_first = 256;
constexpr int fundamental_type_last = fundamental_type_first + 16;

#define ONE_CHAR_TOKENS()                                                      \
  TOKEN_FUNC(Hash, '#')                                                        \
  TOKEN_FUNC(RoundBracketOpen, '(')                                            \
  TOKEN_FUNC(RoundBracketClose, ')')                                           \
  TOKEN_FUNC(Comma, ',')                                                       \
  TOKEN_FUNC(Semicolon, ';')                                                   \
  TOKEN_FUNC(Assignment, '=')                                                  \
  TOKEN_FUNC(Optional, '?')                                                    \
  TOKEN_FUNC(Less, '<')                                                        \
  TOKEN_FUNC(Greater, '>')                                                     \
  TOKEN_FUNC(SquareBracketOpen, '[')                                           \
  TOKEN_FUNC(SquareBracketClose, ']')                                          \
  TOKEN_FUNC(BracketOpen, '{')                                                 \
  TOKEN_FUNC(BracketClose, '}')                                                \
  TOKEN_FUNC(Dot, '.')

enum class TokenId {
  Unknown = 0,
  Colon = ':',

#define TOKEN_FUNC(x, y) x = y,
  ONE_CHAR_TOKENS()
#undef TOKEN_FUNC

  Boolean = fundamental_type_first,
  Int8,
  UInt8,
  Int16,
  UInt16,
  Int32,
  UInt32,
  Int64,
  UInt64,
  Float32,
  Float64 = fundamental_type_last,

  Identifier,
  Number,
  String,
  Vector,
  Message,
  Exception,
  Eof,
  DoubleColon,
  Namespace,
  Interface,
  Object,
  Void,
  In,
  Out,
  Enum,
  Alias,
  Raises,
  OutDirect,
  Helper,
  Trusted,
  Const,
  Module,
  Import,
  QuotedString,
  Stream,
  ServerStream,
  ClientStream,
  BidiStream,
  One,
  Of,
  Fd
};

struct AstStructDecl;
struct AstTypeDecl;
struct AstInterfaceDecl;
struct AstFunctionDecl;
class Context;

enum class NumberFormat { Decimal, Hex, Scientific };

struct AstNumber {
  std::variant<std::int64_t, float, double, bool> value;
  NumberFormat format;
  int max_size = 0;

  std::int64_t decimal() const noexcept
  {
    assert(std::holds_alternative<std::int64_t>(value));
    return std::get<std::int64_t>(value);
  }

  bool is_decimal() const noexcept
  {
    return std::holds_alternative<std::int64_t>(value);
  }
};

class Namespace
{
  Namespace* parent_;
  std::string name_;

  std::vector<Namespace*> children_;
  std::vector<std::pair<std::string, AstTypeDecl*>> types_;
  std::vector<std::pair<std::string, AstNumber>> constants_;
  bool builtin_ = false;

public:
  Namespace()
      : parent_(nullptr)
  {
  }

  Namespace(Namespace* parent, std::string&& name)
      : parent_(parent)
      , name_(std::move(name))
  {
  }

  Namespace(const Namespace&) = delete;
  Namespace& operator=(const Namespace&) = delete;

  ~Namespace()
  {
    for (auto* child : children_)
      delete child;
  }

  void mark_builtin() noexcept { builtin_ = true; }
  bool is_builtin() const noexcept { return builtin_; }

  const std::string& name() const noexcept { return name_; }

  template <typename T> void change_name(T&& new_name) noexcept
  {
    name_ = std::forward<T>(new_name);
  }

  Namespace* parent() const noexcept { return parent_; }

  Namespace* root() noexcept
  {
    auto ptr = this;
    while (ptr->parent())
      ptr = ptr->parent();
    return ptr;
  }

  int length() const noexcept
  {
    int len = 0;
    for (auto ptr = this; ptr; ptr = ptr->parent(), ++len)
      ;
    return len;
  }

  bool is_root(const Context& ctx) const noexcept;

  /** Constructs a path string by joining namespace components with the given delimiter.
   * If start_level is specified, only include namespaces starting from that level (0-based).
   * If level is -1, include all namespaces.
   */
  std::string construct_path(std::string delim, int start_level) const noexcept;

  std::string to_cpp17_namespace(int start_level = -1) const noexcept
  {
    auto path = construct_path(std::string(2, ':'), start_level);
    if (!path.empty() && path[0] == ':' && path[1] == ':')
      return path.substr(2);
    return path;
  }

  std::string to_ts_namespace(int start_level = -1) const noexcept
  {
    auto path = construct_path(std::string(1, '.'), start_level);
    if (!path.empty() && path[0] == '.')
      return path.substr(1);
    return path;
  }

  std::string to_swift_namespace(int start_level = -1) const noexcept
  {
    return to_ts_namespace(start_level); // Swift uses the same namespace separator as TypeScript
  }

  std::string full_idl_namespace() const noexcept
  {
    return to_ts_namespace(0);
  }

  /**
    * Returns the list of namespaces from root to this namespace.
    */
  template <typename Self>
  auto path(this Self& self) noexcept
  {
    std::vector<Self*> result;
    auto ptr = &self;
    while (ptr) {
      result.push_back(ptr);
      ptr = ptr->parent();
    }
    std::reverse(result.begin(), result.end());
    return result;
  }

  /**
    * Finds the common ancestor of two namespaces. Returns <root> if they are in completely different branches.
    */
  static Namespace* find_common_ancestor(Namespace* a, Namespace* b);

  /**
    * Subtracts the common ancestor from "what" and returns the number of levels in the common ancestor.
    * If they are in completely different branches, returns 0 and the full path of "what" is considered as the result.
    */
  static int substract(Namespace* from, Namespace* what);

  bool has_parent(const std::string_view name) const noexcept
  {
    for (auto ptr = parent(); ptr; ptr = ptr->parent()) {
      if (ptr->name() == name)
        return true;
    }
    return false;
  }

  Namespace* find_child(std::string_view str);
  AstNumber* find_constant(std::string_view name);
  AstTypeDecl* find_type(std::string_view str, bool only_this_namespace);
  
  /**
    * Adds a type to the namespace. Returns an error if a type with the same name already exists in this namespace.
    */
  std::expected<bool, std::string> add(const std::string& name, AstTypeDecl* type);
  void add_constant(std::string&& name, AstNumber&& number);
  Namespace* push(std::string&& s) noexcept;
  void push(Namespace* nm) noexcept
  {
    nm->parent_ = this;
    children_.push_back(nm);
  }

  // Accessors for iteration (needed for LSP indexing)
  const std::vector<std::pair<std::string, AstTypeDecl*>>&
  types() const noexcept
  {
    return types_;
  }
  const std::vector<Namespace*>& children() const noexcept { return children_; }

  void print_debug(int indent = 0) const noexcept;
};

enum class FieldType {
  Fundamental,
  Array,
  Vector,
  String,
  Struct,
  Optional,
  Void,
  Object,
  Interface,
  Alias,
  Enum,
  Stream,
  Variant,
  Fd
};

inline bool operator==(std::int64_t x, const AstNumber& n)
{
  assert(std::holds_alternative<std::int64_t>(n.value));
  return std::get<std::int64_t>(n.value) == x;
}

inline bool operator!=(std::int64_t x, const AstNumber& n) { return !(x == n); }

template<class... Ts>
struct overloads : Ts... { using Ts::operator()...; };

inline std::ostream& operator<<(std::ostream& os, const AstNumber& n)
{
  std::visit(overloads
              {
                 [&](int64_t x) {
                   if (n.format == NumberFormat::Hex) {
                     os << "0x" << std::hex;
                     if (n.max_size) {
                       os << std::setfill('0')
                          << std::setw(
                                 static_cast<std::streamsize>(n.max_size) * 2);
                     }
                     os << x;
                     os << std::dec;
                   } else {
                     os << x;
                   }
                 },
                 [&](float x) { os << x; },
                 [&](double x) { os << x; },
                 [&](bool x) { os << x; },
             },
             n.value);
  return os;
}

struct AstTypeDecl {
  FieldType id;
};

// A named type or keyword that appeared in a type expression
// (return types, parameters, fields). Used for LSP hover / definition / tokens.
struct TypeRefSite {
  AstTypeDecl* type = nullptr;
  SourceRange range;
  bool is_keyword = false;
  std::string keyword;
};

struct AstObjectDecl : AstTypeDecl {
  AstObjectDecl() { id = FieldType::Object; }
};

// A file descriptor. Only allowed as a function argument or return value.
struct AstFdDecl : AstTypeDecl {
  AstFdDecl() { id = FieldType::Fd; }
};

struct AstVoidDecl : AstTypeDecl {
  AstVoidDecl() { id = FieldType::Void; }
};

struct AstFundamentalType : AstTypeDecl {
  TokenId token_id;

  AstFundamentalType(TokenId _token_id)
      : token_id(_token_id)
  {
    id = FieldType::Fundamental;
  }
};

struct AstWrapType : AstTypeDecl {
  AstTypeDecl* type;
  AstWrapType(AstTypeDecl* _type)
      : type(_type)
  {
  }

  AstTypeDecl* real_type();
};

struct AstArrayDecl : AstWrapType {
  const int length;

  AstArrayDecl(AstTypeDecl* _type, int _length)
      : AstWrapType(_type)
      , length(_length)
  {
    id = FieldType::Array;
  }
};

struct AstVectorDecl : AstWrapType {
  AstVectorDecl()
      : AstWrapType(nullptr)
  {
    id = FieldType::Vector;
  }

  AstVectorDecl(AstTypeDecl* _type)
      : AstWrapType(_type)
  {
    id = FieldType::Vector;
  }
};

struct AstAliasDecl : AstWrapType, AstNodeWithPosition {
  Namespace* nm;

  AstTypeDecl* get_real_type() const noexcept
  {
    auto t = this;
    while (t->type->id == FieldType::Alias)
      t = static_cast<AstAliasDecl*>(t->type);
    return t->type;
  }

  AstAliasDecl(std::string&& _name, Namespace* _nm, AstTypeDecl* _type)
      : AstWrapType(_type)
      , nm(_nm)
  {
    name = std::move(_name);
    id = FieldType::Alias;
  }
};

enum class StreamKind {
  None,
  Server,
  Client,
  Bidi
};

struct AstStreamDecl : AstWrapType {
  bool direct = false;  // stream<direct T> — zero-copy OwnedDirect path
  StreamKind kind = StreamKind::Server;
  AstTypeDecl* input_type = nullptr;

  AstTypeDecl* stream_in_type() const noexcept
  {
    switch (kind) {
    case StreamKind::Client:
      return type;
    case StreamKind::Bidi:
      return input_type;
    default:
      return nullptr;
    }
  }

  AstTypeDecl* stream_out_type() const noexcept
  {
    switch (kind) {
    case StreamKind::Server:
    case StreamKind::Bidi:
      return type;
    default:
      return nullptr;
    }
  }

  AstStreamDecl()
      : AstWrapType(nullptr)
  {
    id = FieldType::Stream;
  }
};

struct AstStringDecl : AstTypeDecl {
  AstStringDecl() { id = FieldType::String; }
};

struct AstInterfaceDecl : AstTypeDecl, AstNodeWithPosition {
  std::vector<AstFunctionDecl*> fns;
  std::vector<AstInterfaceDecl*> plist;
  bool trusted = false;

  AstInterfaceDecl() { id = FieldType::Interface; }
};

struct AstEnumDecl : AstFundamentalType, AstNodeWithPosition {
  Namespace* nm;
  std::vector<std::pair<std::string, std::pair<AstNumber, bool>>> items;
  std::vector<SourceRange> item_name_ranges;
  // Parallel to items; empty string for an undocumented item.
  std::vector<std::string> item_docs;

  AstEnumDecl()
      : AstFundamentalType(TokenId::UInt32)
  {
    id = FieldType::Enum;
  }
};

struct AstFieldDecl : AstNodeWithPosition {
  AstTypeDecl* type;
  SourceRange type_ref_range; // First named type in the type expression
  std::vector<TypeRefSite> type_refs;
  bool function_argument = false;
  bool input_function_argument;
  std::string_view function_name;
  std::string_view function_argument_name;

  bool is_optional() const noexcept { return type->id == FieldType::Optional; }
};

using struct_id_t = std::string;

struct AstImportDecl {
  std::string import_path; // Path as written in source: "./types.npidl"
  std::filesystem::path resolved_path; // Absolute resolved path
  bool resolved = false;     // True if import was successfully resolved
  std::string error_message; // Error message if resolution failed

  // Position information for LSP
  // Full range: import "./types.npidl";
  //             ^^^^^^^^^^^^^^^^^^^^^^^
  int import_line = 0;
  int import_col = 0;

  // Path range: "./types.npidl"
  //             ^^^^^^^^^^^^^^^
  int path_start_line = 0;
  int path_start_col = 0;
  int path_end_col = 0;
};

struct AstStructDecl : AstTypeDecl, AstNodeWithPosition {
  int version = -1;
  Namespace* nm = nullptr;
  struct_id_t unique_id;
  std::vector<AstFieldDecl*> fields;
  int size = -1;
  int align = -1;
  int exception_id = -1;
  bool flat = true;
  bool internal = false;

  // This is set during built-in types loading to distinguish them from user-defined types with the same namespace
  // And avoid generating helpers for built-in types when processing user-defined types in the same namespace (e.g., nprpc::ObjectId)
  bool is_builtin = false;

  bool is_exception() const noexcept { return exception_id != -1; }
  const struct_id_t& get_function_struct_id();

  AstStructDecl() { id = FieldType::Struct; }
};

struct AstOptionalDecl : AstWrapType {
  AstOptionalDecl(AstTypeDecl* _type)
      : AstWrapType(_type)
  {
    id = FieldType::Optional;
  }
};

struct AstVariantArm {
  std::string name;
  AstTypeDecl* type;
};

struct AstVariantDecl : AstTypeDecl, AstNodeWithPosition {
  Namespace* nm = nullptr;
  std::vector<AstVariantArm> arms;
  AstVariantDecl() { id = FieldType::Variant; }
};

constexpr auto cft(AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Fundamental || type->id == FieldType::Enum);
  return static_cast<AstFundamentalType*>(type);
}

constexpr auto cft(const AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Fundamental || type->id == FieldType::Enum);
  return static_cast<const AstFundamentalType*>(type);
}

constexpr auto cwt(AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Array || type->id == FieldType::Vector ||
         type->id == FieldType::Alias || type->id == FieldType::Optional);
  return static_cast<AstWrapType*>(type);
}

constexpr auto car(AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Array);
  return static_cast<AstArrayDecl*>(type);
}

constexpr auto cvec(AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Vector);
  return static_cast<AstVectorDecl*>(type);
}

constexpr auto cstr(AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::String);
  return static_cast<AstStringDecl*>(type);
}

constexpr auto cobj(AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Object);
  return static_cast<AstObjectDecl*>(type);
}

constexpr auto cflat(AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Struct);
  return static_cast<AstStructDecl*>(type);
}

constexpr auto cenum(AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Enum);
  return static_cast<AstEnumDecl*>(type);
}

constexpr auto cenum(const AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Enum);
  return static_cast<const AstEnumDecl*>(type);
}

constexpr auto calias(AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Alias);
  return static_cast<AstAliasDecl*>(type);
}

constexpr auto calias(const AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Alias);
  return static_cast<const AstAliasDecl*>(type);
}

constexpr auto cifs(AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Interface);
  return static_cast<AstInterfaceDecl*>(type);
}

constexpr auto copt(AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Optional);
  return static_cast<AstOptionalDecl*>(type);
}

constexpr auto cvar(AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Variant);
  return static_cast<AstVariantDecl*>(type);
}

constexpr auto cvar(const AstTypeDecl* type) noexcept
{
  assert(type->id == FieldType::Variant);
  return static_cast<const AstVariantDecl*>(type);
}

inline AstTypeDecl* AstWrapType::real_type()
{
  auto wt = type;
  if (wt->id == FieldType::Alias)
    wt = calias(wt)->get_real_type();
  return wt;
}

enum class ArgumentModifier { In, Out };

struct AstFunctionArgument : AstFieldDecl {
  ArgumentModifier modifier;
  bool direct = false;
};

struct AstFunctionDecl : AstNodeWithPosition {
  uint16_t idx;
  AstTypeDecl* ret_value;
  std::vector<TypeRefSite> ret_type_refs;
  AstStructDecl* in_s = nullptr;
  AstStructDecl* out_s = nullptr;
  AstStructDecl* ex = nullptr;
  std::vector<AstStructDecl*> exceptions;
  std::vector<AstFunctionArgument*> args, in_args, out_args;
  bool is_async;
  // [unreliable] attribute maybe used for quic methods
  bool is_reliable = true;
  // [coroutine]: the servant suspends rather than holding up its connection.
  // A server-side choice; the wire format and clients don't change.
  bool is_coroutine = false;
  bool is_stream;
  StreamKind stream_kind = StreamKind::None;
  AstStreamDecl* stream_decl = nullptr;
  AstFunctionArgument* stream_arg = nullptr;
  // An fd among the arguments or as the return value: only a transport that
  // can pass descriptors can carry the call.
  bool uses_fd = false;

  bool is_void() const noexcept { return ret_value->id == FieldType::Void; }
  bool is_throwing() const noexcept { return !exceptions.empty(); }
};

template <typename IdType, typename T> class List
{
  static_assert(std::is_pointer_v<T>);
  std::vector<std::tuple<IdType, T>> items_;

public:
  T get(const IdType& id)
  {
    if (auto it = std::find_if(items_.begin(), items_.end(),
                               [id](auto& t) { return std::get<0>(t) == id; });
        it != items_.end()) {
      return std::get<1>(*it);
    }
    return nullptr;
  }
  void put(const IdType& id, T item) { items_.emplace_back(id, item); }
  void clear() { items_.clear(); }
  auto begin() { return items_.begin(); }
  auto end() { return items_.end(); }
};

using AFFAList = List<struct_id_t, AstStructDecl*>;

// Owns AST nodes allocated during a parse. Resetting the pool destroys every
// node (calling typed destructors) so a later reparse can start from scratch
// without leaking or seeing stale symbol-table entries.
class AstPool
{
  std::vector<std::unique_ptr<void, void (*)(void*)>> nodes_;

public:
  AstPool() = default;
  AstPool(const AstPool&) = delete;
  AstPool& operator=(const AstPool&) = delete;

  ~AstPool() { reset(); }

  template <typename T, typename... Args> T* create(Args&&... args)
  {
    T* p = new T(std::forward<Args>(args)...);
    nodes_.emplace_back(p, [](void* x) { delete static_cast<T*>(x); });
    return p;
  }

  void reset()
  {
    while (!nodes_.empty())
      nodes_.pop_back();
  }
};

class Context
{
  AstPool pool_;
  Namespace* nm_global_; // Truly global root, always anonymous
  Namespace* nm_root_;   // User's module namespace root (point to nm_global_ or child)
  Namespace* nm_cur_;
  int exception_id_last = -1;
  bool parsing_builtins_ = false;
  bool has_enum_declaration_ = false;
  bool has_other_declaration_ = false;

  std::string module_name;
  int module_level = 0;
  std::unordered_set<AstStructDecl*> structs_with_helpers_;

  // File stack for tracking imports
  // Stack always contains at least one element (the main/current file)
  // When parsing imports, we push the imported file onto stack
  struct FileContext {
    std::filesystem::path file_path;
    std::string base_name;
    Namespace* namespace_at_entry; // Namespace state when file started parsing
  };
  std::vector<FileContext> file_stack_;


public:
  struct BuiltinTypeInfo {
    AstStructDecl* object_id_struct = nullptr;
  } builtin_types_info_;

  AFFAList affa_list;
  int m_struct_n_ = 0;
  std::vector<AstStructDecl*> exceptions;
  std::vector<AstStructDecl*> builtin_exceptions;
  std::vector<AstInterfaceDecl*> interfaces;
  std::vector<AstImportDecl*> imports; // All imports in this file

  const std::string& current_file() const noexcept
  {
    assert(!file_stack_.empty());
    return file_stack_.back().base_name;
  }

  const std::filesystem::path& get_file_path() const noexcept
  {
    assert(!file_stack_.empty());
    return file_stack_.back().file_path;
  }

  std::string current_file_path() const noexcept
  {
    assert(!file_stack_.empty());
    const auto& file_path = file_stack_.back().file_path;
    // Use canonical path if file exists, otherwise use absolute path
    // This is safe for LSP mode where file might not exist on disk yet
    std::error_code ec;
    auto canonical = std::filesystem::canonical(file_path, ec);
    if (!ec) {
      return canonical.string();
    }
    return std::filesystem::absolute(file_path).string();
  }

  const std::string& module() const noexcept { return module_name; }

  void set_module_name(std::vector<std::string>&& name_parts);
  int get_module_level() const noexcept { return module_level; }

  int next_exception_id() noexcept { return ++exception_id_last; }

  auto push_namespace(std::string&& s)
  {
    nm_cur_ = nm_cur_->push(std::move(s));
    if (parsing_builtins_)
      nm_cur_->mark_builtin();
    return nm_cur_;
  }

  void pop_namespace()
  {
    nm_cur_ = nm_cur_->parent();
    assert(nm_cur_);
  }

  Namespace* nm_cur() { return nm_cur_; }

  template<typename Self>
  auto nm_root(this Self&& self) { return self.nm_root_; }

  template<typename Self>
  auto nm_global(this Self&& self) { return self.nm_global_; }

  Namespace* set_namespace(Namespace* nm)
  {
    auto old = nm_cur_;
    nm_cur_ = nm;
    return old;
  }

  auto get_structs_with_helpers() const noexcept { return structs_with_helpers_; }
  bool struct_has_helpers(AstStructDecl* s) const noexcept { return structs_with_helpers_.contains(s); }

  void mark_struct_as_having_helpers(AstStructDecl* s)
  {
    structs_with_helpers_.insert(s);
  }

  bool is_nprpc_base() const noexcept
  {
    assert(!file_stack_.empty());
    return file_stack_.back().base_name == "nprpc_base";
  }

  bool is_nprpc_nameserver() const noexcept
  {
    assert(!file_stack_.empty());
    return file_stack_.back().base_name == "nprpc_nameserver";
  }

  // Push new file onto stack (for imports)
  void push_file(std::filesystem::path new_file_path)
  {
    std::string new_base_name =
        new_file_path.filename().replace_extension().string();
    std::transform(new_base_name.begin(), new_base_name.end(),
                   new_base_name.begin(),
                   [](char c) { return c == '.' ? '_' : ::tolower(c); });

    file_stack_.push_back(FileContext{
        .file_path = std::move(new_file_path),
        .base_name = std::move(new_base_name),
        .namespace_at_entry = nm_cur_ // Save namespace for restoration
    });
  }

  // Pop back to previous file after import completes
  void pop_file()
  {
    if (file_stack_.size() <= 1) {
      throw std::runtime_error(
          "Cannot pop file: only main file remains in stack");
    }

    // Restore namespace from the file being popped
    nm_cur_ = file_stack_.back().namespace_at_entry;
    file_stack_.pop_back();
  }

  // Check if we're currently parsing an imported file
  bool is_in_import() const noexcept
  {
    return file_stack_.size() > 1; // More than just main file
  }

  // Get the depth of import nesting (0 = main file, 1 = first import, etc.)
  size_t import_depth() const noexcept
  {
    return file_stack_.size() > 0 ? file_stack_.size() - 1 : 0;
  }

  // Get path of the file that imported current file (if any)
  std::optional<std::filesystem::path> parent_file_path() const noexcept
  {
    if (file_stack_.size() < 2)
      return std::nullopt;
    return file_stack_[file_stack_.size() - 2].file_path;
  }

  AstStructDecl& get_struct_by_path(std::string_view path) const;

  template <typename T, typename... Args> T* make(Args&&... args)
  {
    return pool_.create<T>(std::forward<Args>(args)...);
  }

  // Destroy the AST and symbol table and re-initialize for a fresh parse.
  // Keeps the current file path (or uses `file_path` if provided).
  void reset();
  void reset(std::filesystem::path file_path);

  // Update the main file path used by the lexer and error messages.
  void set_file_path(std::filesystem::path file_path);

  Context(std::filesystem::path initial_file_path = "<in-memory>")
      : nm_global_(new Namespace(nullptr, "<root>"))  // Global root, always anonymous
      , nm_root_(nm_global_)         // Initially points to global
      , nm_cur_(nm_global_)
  {
    init_file_stack(std::move(initial_file_path));
  }

  Context(const Context&) = delete;
  Context& operator=(const Context&) = delete;
  Context(Context&&) = delete;
  Context& operator=(Context&&) = delete;
  ~Context();
  
  // Set parsing builtins mode. When true, module declaration creates
  // child namespace instead of renaming root.
  void set_parsing_builtins(bool value) noexcept { parsing_builtins_ = value; }
  bool is_parsing_builtins() const noexcept { return parsing_builtins_; }

  void record_enum_declaration() noexcept
  {
    if (!parsing_builtins_)
      has_enum_declaration_ = true;
  }

  void record_other_declaration() noexcept
  {
    if (!parsing_builtins_)
      has_other_declaration_ = true;
  }

  bool is_enum_only() const noexcept
  {
    return has_enum_declaration_ && !has_other_declaration_;
  }

  // Reset context state after parsing builtins.
  // Keeps builtins in nm_global_, resets nm_root_ and nm_cur_ to global root.
  void reset_after_builtins()
  {
    parsing_builtins_ = false;
    nm_root_ = nm_global_;
    nm_cur_ = nm_global_;
    // Module name/level should already be 0 since builtins don't set them
    // Don't touch file_stack_ - it was set up by constructor
    // Don't clear exceptions/interfaces/imports - those are file-level
    builtin_types_info_.object_id_struct = &get_struct_by_path("nprpc::detail::ObjectId");
    exception_id_last = -1; // Reset exception ID counter after builtins
    builtin_exceptions = std::move(exceptions); // Move built-in exceptions to separate vector
  }

  BuiltinTypeInfo get_builtin_types_info() const noexcept { return builtin_types_info_; }

private:
  void init_file_stack(std::filesystem::path file_path);
  static std::string make_base_name(const std::filesystem::path& file_path);
}; // Context


inline bool Namespace::is_root(const Context& ctx) const noexcept
{
  // A namespace is considered root if it's the root namespace of the current file
  return this == ctx.nm_root();
}

// RAII guard for file context - ensures pop_file() is called even on exception
class FileContextGuard
{
  Context& ctx_;
  bool dismissed_ = false;

public:
  explicit FileContextGuard(Context& ctx, std::filesystem::path file_path)
      : ctx_(ctx)
  {
    ctx_.push_file(std::move(file_path));
  }

  ~FileContextGuard()
  {
    if (!dismissed_) {
      try {
        ctx_.pop_file();
      } catch (...) {
        // Suppress exceptions in destructor
      }
    }
  }

  // Call this if you want to handle pop manually
  void dismiss() noexcept { dismissed_ = true; }

  // Delete copy/move to prevent misuse
  FileContextGuard(const FileContextGuard&) = delete;
  FileContextGuard& operator=(const FileContextGuard&) = delete;
  FileContextGuard(FileContextGuard&&) = delete;
  FileContextGuard& operator=(FileContextGuard&&) = delete;
};

} // namespace npidl
