// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#include <algorithm>

#include <cassert>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <functional>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include <boost/container/small_vector.hpp>

#include "ast.hpp"
#include "builder.hpp"
#include "lexer_parser_interfaces.hpp"
#include "parser_factory.hpp"
#include "parser_interfaces.hpp"
#include "utils.hpp"

#include <nprpc/impl/misc/colored_cout.h>

// LSP Helper Function Implementation
#include "parse_for_lsp.hpp"
#include "parser_interfaces.hpp"

namespace npidl {

struct Token {
  TokenId id;
  std::string name;
  std::string_view static_name;
  // Text of the `///` lines immediately above this token, markers stripped.
  // Parser rules that start a declaration copy it onto the AST node.
  std::string doc;
  int line;
  int col;

  Token()
      : id(TokenId::Unknown)
      , line(0)
      , col(0)
  {
  }

  Token(TokenId _id, int _line = 0, int _col = 0)
      : id(_id)
      , line(_line)
      , col(_col)
  {
  }

  Token(TokenId _id, std::string_view _name, int _line = 0, int _col = 0)
      : id(_id)
      , name(_name)
      , line(_line)
      , col(_col)
  {
  }

  Token(TokenId _id,
        std::string_view _name,
        std::string_view _static_name,
        int _line = 0,
        int _col = 0)
      : id(_id)
      , name(_name)
      , static_name(_static_name)
      , line(_line)
      , col(_col)
  {
  }

  bool operator==(TokenId id) const noexcept { return this->id == id; }

  bool operator==(char id) const noexcept
  {
    return this->id == static_cast<TokenId>(id);
  }

  bool operator!=(TokenId id) const noexcept { return !(operator==(id)); }

  bool operator!=(char id) const noexcept { return !(operator==(id)); }

  bool is_fundamental_type() const noexcept
  {
    return static_cast<int>(id) >= fundamental_type_first &&
           static_cast<int>(id) <= fundamental_type_last;
  }

  std::string_view to_string_view() const noexcept
  {
    if (id == TokenId::Identifier || id == TokenId::Number)
      return std::string_view(name);
    if (static_cast<int>(id) < fundamental_type_first) {
      return std::string_view((char*)&id, 1);
    } else {
      return static_name;
    }
  }
};

std::ostream& operator<<(std::ostream& os, const Token& t)
{
  os << "id: " << static_cast<int>(t.id) << " n: " << t.to_string_view();
  return os;
}

template <typename Key, typename T, size_t Size> struct Map {
  const std::pair<Key, T> (&items_)[Size];

  constexpr std::optional<std::pair<Key, T>> find(const Key& key) const noexcept
  {
    const auto it = std::find_if(items_, items_ + Size, [&key](const auto& x) {
      return x.first == key;
    });

    if (it != (items_ + Size)) {
      return *it;
    } else {
      return {};
    }
  }
};

class Lexer : public ILexer
{
  static constexpr char quote_char = '\'';
  ISourceProvider& source_provider_;
  Context& ctx_;
  std::string text_;
  const char* ptr_;
  int line_ = 1;
  int col_ = 1;
  // Line of the last token handed out, to tell a leading `///` from a
  // trailing one.
  int last_token_line_ = 0;
  std::string pending_doc_;

  static constexpr bool is_digit(char c) noexcept
  {
    return c >= '0' && c <= '9';
  }
  static constexpr bool is_letter_or_underscore(char c) noexcept
  {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
  }
  static constexpr bool is_valid_name(char c) noexcept
  {
    return is_digit(c) || is_letter_or_underscore(c) || c == '_';
  }

  static constexpr bool is_delimeter(char c) noexcept
  {
    // clang-format off
    switch (c) {
    case ' ': case '\0': case '\n': case '\t': case '{': case '}': case '<': case '>':
    case '[': case ']': case '(': case ')': case ':': case ',': case ';': case '/':
    case '=': case '?': case '.':
      return true;
    default:
      return false;
    }
    //clang-format on
  }

  void skip_wp() noexcept
  {
    while (*ptr_ == ' ' || *ptr_ == '\n' || *ptr_ == '\t')
      next();
  }

  void skip_line_comment()
  {
    while (*ptr_ != '\n' && *ptr_ != '\0')
      next();
  }

  // Consumes one `///` line (ptr_ just past the third slash) into
  // pending_doc_. Only a comment that begins its line is documentation: a
  // trailing `/// ...` after code would otherwise attach to whatever
  // declaration happens to come next.
  void read_doc_line(bool leading)
  {
    if (!leading) {
      skip_line_comment();
      return;
    }
    if (cur() == ' ')
      next();
    const char* begin = ptr_;
    skip_line_comment();
    const char* end = ptr_;
    if (end != begin && *(end - 1) == '\r')
      --end;
    if (!pending_doc_.empty())
      pending_doc_ += '\n';
    pending_doc_.append(begin, end);
  }

  void skip_comments()
  {
    while (*ptr_ != '\0' && !(*ptr_ == '*' && *(ptr_ + 1) == '/'))
      next();
    if (*ptr_ != '\0') {
      ptr_ += 2;
      col_ += 2;
    }
  }

  char cur() const noexcept { return *ptr_; }

  void next() noexcept
  {
    if (*ptr_ == '\t') {
      col_ += 2;
    } else if (*ptr_ == '\n') {
      col_ = 1;
      ++line_;
    } else {
      ++col_;
    }
    ++ptr_;
  }

  char look() const noexcept { return *(ptr_ + 1); }

  std::string read_number()
  {
    const char* begin = ptr_;

    bool hex = false;

    while (!is_delimeter(cur())) {
      if (cur() == 'x') {
        if (hex)
          throw lexical_error(ctx_.current_file_path(), line_, col_,
                              "Incorrect hexadecimal number.");
        hex = true;
      } else if (hex) {
        auto c = std::tolower(cur());
        if (!(is_digit(c) || (c >= 'a' && c <= 'f'))) {
          throw lexical_error(ctx_.current_file_path(), line_, col_, "Error.");
        }
      } else if (!is_digit(cur())) {
        throw lexical_error(ctx_.current_file_path(), line_, col_, "Error.");
      }
      next();
    }
    return std::string(begin, ptr_ - begin);
  }

  Token read_string(int tok_line, int tok_col)
  {
    assert(is_letter_or_underscore(cur()));

    const char* begin = ptr_;

    while (!is_delimeter(cur())) {
      if (!is_valid_name(cur()))
        throw lexical_error(ctx_.current_file_path(), line_, col_, "Error.");
      next();
    }

    using namespace std::string_view_literals;

    static constexpr std::pair<std::string_view, TokenId> alphabet[] = {
        {"boolean"sv, TokenId::Boolean},
        {"i8"sv, TokenId::Int8},
        {"u8"sv, TokenId::UInt8},
        {"i16"sv, TokenId::Int16},
        {"u16"sv, TokenId::UInt16},
        {"i32"sv, TokenId::Int32},
        {"u32"sv, TokenId::UInt32},
        {"i64"sv, TokenId::Int64},
        {"u64"sv, TokenId::UInt64},
        {"f32"sv, TokenId::Float32},
        {"f64"sv, TokenId::Float64},
        {"vector"sv, TokenId::Vector},
        {"string"sv, TokenId::String},
        {"message"sv, TokenId::Message},
        {"namespace"sv, TokenId::Namespace},
        {"interface"sv, TokenId::Interface},
        {"object"sv, TokenId::Object},
        {"void"sv, TokenId::Void},
        {"in"sv, TokenId::In},
        {"out"sv, TokenId::Out},
        {"enum"sv, TokenId::Enum},
        {"alias"sv, TokenId::Alias},
        {"exception"sv, TokenId::Exception},
        {"raises"sv, TokenId::Raises},
        {"direct"sv, TokenId::OutDirect},
        {"helper"sv, TokenId::Helper},
        {"const"sv, TokenId::Const},
        {"module"sv, TokenId::Module},
        {"import"sv, TokenId::Import},
        {"stream"sv, TokenId::Stream},
        {"server_stream"sv, TokenId::ServerStream},
        {"client_stream"sv, TokenId::ClientStream},
        {"bidi_stream"sv, TokenId::BidiStream},
        {"one"sv, TokenId::One},
        {"of"sv, TokenId::Of},
        {"fd"sv, TokenId::Fd},
    };

    static constexpr Map<std::string_view, TokenId,
                         sizeof(alphabet) /
                             sizeof(std::pair<std::string_view, TokenId>)>
        map{alphabet};

    auto const str = std::string_view(begin, ptr_);

    if (auto o = map.find(str); o) {
      return Token(o.value().second, {}, o.value().first, tok_line, tok_col);
    }

    if (str == "true")
      return Token(TokenId::Number, "1", tok_line, tok_col);
    if (str == "false")
      return Token(TokenId::Number, "0", tok_line, tok_col);

    return Token(TokenId::Identifier, std::string(str), tok_line, tok_col);
  }

public:
  int col() const noexcept override { return col_; }
  int line() const noexcept override { return line_; }

  // Accessor for Parser to create child lexers for imports
  ISourceProvider& get_source_provider() override { return source_provider_; }

  Token tok() override
  {
    Token t = next_token();
    t.doc = std::move(pending_doc_);
    pending_doc_.clear();
    last_token_line_ = t.line;
    return t;
  }

  Token next_token()
  {
    skip_wp();
    int tok_line = line_;
    int tok_col = col_;

    switch (cur()) {
    case '\0':
      return Token(TokenId::Eof, tok_line, tok_col);
    case ':':
      next();
      if (cur() == ':') {
        next();
        return Token(TokenId::DoubleColon, tok_line, tok_col);
      }
      return Token(TokenId::Colon, tok_line, tok_col);

#define TOKEN_FUNC(x, y)                                                       \
  case y:                                                                      \
    next();                                                                    \
    return Token(TokenId::x, tok_line, tok_col);
      ONE_CHAR_TOKENS()
#undef TOKEN_FUNC

    case '/':
      next();
      if (cur() == '/') {
        next();
        // Exactly three slashes: `////` and longer are separator lines.
        if (cur() == '/' && look() != '/') {
          next();
          read_doc_line(tok_line != last_token_line_);
        } else {
          skip_line_comment();
        }
      } else if (cur() == '*') {
        next();
        skip_comments();
      } else {
        throw lexical_error(ctx_.current_file_path(), line_, col_,
                            "Unknown token '/'.");
      }
      return next_token();
    case quote_char: {
      next();
      const char* begin = ptr_;
      while (cur() != quote_char) {
        if (cur() == '\0' || cur() == '\n') {
          throw lexical_error(ctx_.current_file_path(), line_, col_,
                              "Unterminated quoted string.");
        }
        next();
      }
      std::string str(begin, ptr_ - begin);
      assert(cur() == quote_char);
      next(); // skip closing quote
      return Token(TokenId::QuotedString, str, tok_line, tok_col);
    }
    default:
      if (is_digit(cur())) {
        return Token(TokenId::Number, read_number(), tok_line, tok_col);
      } else if (is_letter_or_underscore(cur())) {
        return read_string(tok_line, tok_col);
      } else {
        using namespace std::string_literals;
        throw lexical_error(ctx_.current_file_path(), line_, col_,
                            "Unknown token '"s + cur() + "'");
      }
    };
  }

  // Single constructor - source provider injected
  Lexer(ISourceProvider& source_provider, Context& ctx)
      : source_provider_(source_provider)
      , ctx_(ctx)
      , text_(source_provider.read_file(ctx.get_file_path()))
  {
    text_ += '\0';
    ptr_ = text_.c_str();
  }
};

template <typename T, size_t MaxSize> class Queue
{
  T* begin_;
  T* end_;
  size_t size_;
  alignas(T) std::byte storage_[sizeof(T) * MaxSize];

  T* data() noexcept
  {
    return std::launder(reinterpret_cast<T*>(&storage_[0]));
  }

public:
  void push_back(const T& t) noexcept
  {
    assert(size() < MaxSize);
    if (end_ == data() + MaxSize) {
      end_ = data();
    }
    new (end_++) T(t);
    size_++;
  }

  void push_back(T&& t) noexcept
  {
    assert(size() < MaxSize);
    if (end_ == data() + MaxSize) {
      end_ = data();
    }
    new (end_++) T(std::move(t));
    size_++;
  }

  T&& pop_front() noexcept
  {
    assert(size() > 0);
    if (begin_ == data() + MaxSize) {
      begin_ = data();
    }
    size_--;
    return std::move(*begin_++);
  }

  T& back() noexcept
  {
    assert(size() > 0);
    return *(end_ - 1);
  }

  size_t size() const noexcept { return size_; }

  void clear() noexcept
  {
    size_ = 0;
    begin_ = end_ = data();
  }

  T& operator[](size_t ix)
  {
    int64_t diff = (data() + MaxSize) - (begin_ + ix);
    return diff > 0 ? *(begin_ + ix) : *(data() + ((int64_t)ix + diff));
  }

  Queue() { clear(); }
};

#define throw_error(msg)                                                       \
  throw parser_error(ctx_.current_file_path(), lex_.line(), lex_.col(), msg);

#define throw_unexpected_token(tok)                                            \
  throw parser_error(ctx_.current_file_path(), lex_.line(), lex_.col(),        \
                     "Unexpected token: '" +                                   \
                         std::string(tok.to_string_view()) + '\'');
// clang-format off

// Simple Recursive Descent Parser
// Every rule is called via Parser::check() which saves/restores lookahead state
//
// NPIDL Grammar (EBNF):
//   file           ::= stmt_decl* EOF
//   stmt_decl      ::= const_decl | namespace_decl | attributes_decl? (interface_decl | struct_decl)
//                      | enum_decl | alias_decl | module_decl | ';'
//   module_decl    ::= 'module' (IDENTIFIER '.')* IDENTIFIER ';'
//   const_decl     ::= 'const' IDENTIFIER '=' NUMBER ';'
//   namespace_decl ::= 'namespace' IDENTIFIER '{' stmt_decl* '}'
//   alias_decl     ::= 'alias' IDENTIFIER '=' type_decl ';'
//   enum_decl      ::= 'enum' IDENTIFIER (':' fundamental_type)? '{' enum_item (',' enum_item)* '}'
//   enum_item      ::= IDENTIFIER ('=' NUMBER)?
//   interface_decl ::= 'interface' IDENTIFIER (':' IDENTIFIER (',' IDENTIFIER)*)? '{' function_decl* '}'
//   struct_decl    ::= '('message' | 'exception') IDENTIFIER '{' (field_decl ';' | version_decl)* '}'
//   function_decl  ::= ('async' | type_decl) IDENTIFIER '(' (arg_decl (',' arg_decl)*)? ')' (';' | 'raises' '(' IDENTIFIER (',' IDENTIFIER)* ')' ';')
//   field_decl     ::= (IDENTIFIER | 'message') '?'? ':' type_decl
//   arg_decl       ::= (IDENTIFIER | 'message') '?'? ':' ('in' | 'out' 'direct'?) type_decl
//   type_decl      ::= fundamental_type array_or_vec_decl? | IDENTIFIER array_or_vec_decl?
//                      | 'vector' '<' type_decl '>' | 'string' array_or_vec_decl?
//                      | 'void' | 'object' | 'stream' '<' type_decl '>'
//   array_or_vec_decl     ::= '[' (IDENTIFIER | NUMBER) ']'
//   version_decl   ::= '#' 'version' NUMBER
//   attributes_decl::= '[' (IDENTIFIER '=' (IDENTIFIER | NUMBER))? ']' attributes_decl?

// clang-format on
class Parser : public IParser
{
  friend struct PeekGuard;
  Lexer& lex_;

  static constexpr int64_t max_lookahead_tok_n = 5;
  Queue<Token, max_lookahead_tok_n> tokens_;

  bool done_ = false;
  size_t tokens_looked_ = 0;
  Context& ctx_;
  builders::BuildGroup& builder_;
  IImportResolver& import_resolver_;
  IErrorHandler& error_handler_;
  bool lsp_mode_ = false;

  // Error recovery support (no longer stores errors - delegated to
  // error_handler_)
  bool panic_mode_ = false;

  using attributes_t =
      boost::container::small_vector<std::pair<std::string, std::string>, 2>;

  class PeekGuard
  {
    Parser& parser_;
    size_t saved_;
    bool discard_;

  public:
    PeekGuard(Parser& parser)
        : parser_(parser)
        , saved_(parser.tokens_looked_)
        , discard_(false)
    {
    }

    ~PeekGuard()
    {
      if (!discard_)
        parser_.tokens_looked_ = saved_;
    }

    void flush()
    {
      discard_ = true;
      parser_.flush();
    }
  };

  // peek is a one confusing method!
  Token& peek()
  {
    assert(tokens_looked_ < max_lookahead_tok_n);
    Token* tok;
    if (tokens_looked_ >= tokens_.size()) {
      tokens_.push_back(lex_.tok());
      tok = &tokens_.back();
    } else {
      tok = &tokens_[tokens_looked_];
    }
    tokens_looked_++;
    return *tok;
  }

  Token match(TokenId id)
  {
    Token t;

    if (tokens_.size() == 0) {
      t = lex_.tok();
    } else {
      t = tokens_.pop_front();
    }

    if (t != id) {
      throw_unexpected_token(t);
    }

    return t;
  }

  Token match(char id) { return match(static_cast<TokenId>(id)); }

  void flush()
  {
    tokens_looked_ = 0;
    tokens_.clear();
  }

  template <class MemFn, typename... Args> bool check(MemFn Pm, Args&&... args)
  {
    auto const saved = tokens_looked_;
    if (std::invoke(Pm, this, std::forward<Args>(args)...))
      return true;
    tokens_looked_ = saved;
    return false;
  }

  template <class MemFn, typename... Args>
  bool maybe(bool& result, MemFn Pm, Args&&... args)
  {
    result = check(Pm, std::forward<Args>(args)...);
    return true;
  }

  template <typename T>
  static std::from_chars_result parse_float(const std::string& str, T& value)
  {
#if defined(__APPLE__)
    // libc++ has std::from_chars for floating point only from macOS 26.
    char* end = nullptr;
    errno = 0;
    if constexpr (std::is_same_v<T, float>)
      value = std::strtof(str.c_str(), &end);
    else
      value = std::strtod(str.c_str(), &end);
    if (end == str.c_str())
      return {end, std::errc::invalid_argument};
    return {end, errno == ERANGE ? std::errc::result_out_of_range : std::errc{}};
#else
    return std::from_chars(str.data(), str.data() + str.size(), value);
#endif
  }

  AstNumber parse_number(const Token& tok)
  {
    const auto& str = tok.name;

    std::int64_t i64;
    float flt32;
    double flt64;

    if (str.size() > 2 && str[0] == '0' && str[1] == 'x') {
      auto result =
          std::from_chars(str.data() + 2, str.data() + str.size(), i64, 16);
      if (result.ec != std::errc()) {
        throw_error("Hex number.std::from_chars returned: " +
                    std::make_error_code(result.ec).message());
      }
      return AstNumber{i64, NumberFormat::Hex};
    } else if (str.find('.') != std::string::npos) {
      if (str.back() == 'f') {
        auto result = parse_float(str, flt32);
        if (result.ec != std::errc()) {
          throw_error("Float32 number.std::from_chars returned: " +
                      std::make_error_code(result.ec).message());
        }
        return AstNumber{flt32, NumberFormat::Decimal};
      } else {
        auto result = parse_float(str, flt64);
        if (result.ec != std::errc()) {
          throw_error("Float64 number.std::from_chars returned: " +
                      std::make_error_code(result.ec).message());
        }
        return AstNumber{flt64, NumberFormat::Decimal};
      }
    } else {
      auto result =
          std::from_chars(str.data(), str.data() + str.size(), i64, 10);
      if (result.ec != std::errc()) {
        throw_error("Integer number.std::from_chars returned: " +
                    std::make_error_code(result.ec).message());
      }
      return AstNumber{i64, NumberFormat::Decimal};
    }
  }

  // Helper to convert Token to SourcePosition
  SourcePosition token_position(const Token& tok) const
  {
    return SourcePosition(tok.line, tok.col);
  }

  // Helper to get current lexer position
  SourcePosition current_position() const
  {
    return SourcePosition(lex_.line(), lex_.col());
  }

  // Helper to set position on AST node (when we have start token and know
  // current end)
  template <typename T>
  void set_node_position(T* node, const Token& start_token)
  {
    node->set_position(token_position(start_token), current_position());
  }

  template <typename T>
  void set_name_from_token(T* node, const Token& name_token)
  {
    uint32_t length = name_token.name.empty()
                          ? 1u
                          : static_cast<uint32_t>(name_token.name.size());
    node->set_name_position(static_cast<uint32_t>(name_token.line),
                            static_cast<uint32_t>(name_token.col), length);
  }

  template <typename T, typename... Args> T* ast(Args&&... args)
  {
    return ctx_.make<T>(std::forward<Args>(args)...);
  }

  // array_or_vec_decl ::= '[' (IDENTIFIER | NUMBER)? ']'
  bool array_or_vec_decl(AstTypeDecl*& type)
  {
    if (peek() != TokenId::SquareBracketOpen)
      return false;

    flush();

    int64_t length = -1;
    Token tok;
    if (check(&Parser::one1, TokenId::Identifier, std::ref(tok))) {
      auto value = ctx_.nm_cur()->find_constant(tok.name);
      if (!value) {
        throw_error("Unknown constant: \"" + tok.name + "\". Make sure it's defined before use with 'const'.");
      }
      if (!value->is_decimal()) {
        throw_error("Constant \"" + tok.name + "\" is not a decimal value. Only decimal constants can be used for array sizes.");
      }
      length = value->decimal();
    } else if (check(&Parser::one1, TokenId::Number, std::ref(tok))) {
      length = std::atoi(tok.name.c_str());
    } else {
      // then it's a vector with dynamic length
    }

    match(TokenId::SquareBracketClose);

    if (length == 0) {
      throw_error("Array length cannot be zero.");
    } else if (length > 0) {
      type = ast<AstArrayDecl>(type, static_cast<int>(length));
    } else {
      type = ast<AstVectorDecl>(type);
    }

    return true;
  }

  // is_double_colon ::= '::'
  bool is_double_colon() { return peek() == TokenId::DoubleColon; }

  // get_type_namespace ::= '::' namespace_path | parent_namespace_path | current_namespace_path
  // namespace_path ::= IDENTIFIER ('::' IDENTIFIER)*
  bool get_type_namespace(Namespace*& nm, Token& type)
  {
    auto parse_namespace = [&]() {
      do {
        type = match(TokenId::Identifier);
        if (auto next = nm->find_child(type.name); next) {
          match(TokenId::DoubleColon);
          nm = next;
        } else {
          return;
        }
        flush();
      } while (check(&Parser::is_double_colon));
      type = match(TokenId::Identifier);
    };

    auto first_tok = peek();

    if (first_tok == TokenId::DoubleColon) {
      flush();
      nm = ctx_.nm_global();  // Use global root for :: prefix
      parse_namespace();
      return true;
    }

    // Check if first_tok is a child of current namespace
    if (auto child = nm->find_child(first_tok.name); child) {
      // Need to check if next token is :: to confirm namespace path
      PeekGuard pg(*this);
      if (peek() == TokenId::DoubleColon) {
        pg.flush();
        nm = child;
        parse_namespace();
        return true;
      }
      // Not a namespace path, fall through
    }

    // Check if first_tok is a child of global root (for builtins like nprpc::)
    if (nm != ctx_.nm_global()) {
      if (auto child = ctx_.nm_global()->find_child(first_tok.name); child) {
        PeekGuard pg(*this);
        if (peek() == TokenId::DoubleColon) {
          pg.flush();
          nm = child;
          parse_namespace();
          return true;
        }
      }
    }

    return false;
  }

  std::string_view token_lexed_text(const Token& tok) const
  {
    if (!tok.name.empty())
      return tok.name;
    return tok.static_name;
  }

  SourceRange range_from_token(const Token& tok) const
  {
    auto text = token_lexed_text(tok);
    uint32_t len = text.empty() ? 1u : static_cast<uint32_t>(text.size());
    return SourceRange(static_cast<uint32_t>(tok.line),
                       static_cast<uint32_t>(tok.col),
                       static_cast<uint32_t>(tok.line),
                       static_cast<uint32_t>(tok.col) + len - 1);
  }

  void note_type_ref(std::vector<TypeRefSite>& sites,
                     AstTypeDecl* type,
                     const Token& tok)
  {
    TypeRefSite site;
    site.type = type;
    site.range = range_from_token(tok);
    sites.push_back(std::move(site));
  }

  void note_keyword(std::vector<TypeRefSite>& sites, const Token& tok)
  {
    TypeRefSite site;
    site.range = range_from_token(tok);
    site.is_keyword = true;
    site.keyword = std::string(token_lexed_text(tok));
    sites.push_back(std::move(site));
  }

  // type_decl ::= fundamental_type array_or_vec_decl?
  //             | IDENTIFIER array_or_vec_decl?
  //             | 'vector' '<' type_decl '>'
  //             | 'string' array_or_vec_decl?
  //             | 'void'
  //             | 'object'
  //             | 'stream' '<' type_decl '>'
  bool type_decl(AstTypeDecl*& type)
  {
    std::vector<TypeRefSite> unused;
    return type_decl_collect(type, unused);
  }

  bool type_decl1(AstTypeDecl*& type, Token& type_ref_token)
  {
    std::vector<TypeRefSite> sites;
    if (!type_decl_collect(type, sites))
      return false;
    type_ref_token = Token{};
    return true;
  }

  bool type_decl_collect(AstTypeDecl*& type, std::vector<TypeRefSite>& sites)
  {
    type = nullptr;

    auto nm = ctx_.nm_cur();
    Token t;

    if (check(&Parser::get_type_namespace, std::ref(nm), std::ref(t))) {
      flush();
    } else {
      t = peek();
    }

    if (t.is_fundamental_type()) {
      flush();
      type = ast<AstFundamentalType>(t.id);
      check(&Parser::array_or_vec_decl, std::ref(type));
      return true;
    }

    switch (t.id) {
    case TokenId::Identifier:
      flush();
      type = nm->find_type(t.name, false);
      if (!type) {
        throw_error("Unknown type '" + t.name + "'. Did you forget to import it or define it before use?");
      }
      note_type_ref(sites, type, t);
      check(&Parser::array_or_vec_decl, std::ref(type));
      return true;
    case TokenId::Vector:
      flush();
      type = ast<AstVectorDecl>();
      match('<');
      if (!check(&Parser::type_decl_collect,
                 std::ref(static_cast<AstVectorDecl*>(type)->type),
                 std::ref(sites)))
        throw_error("Expected a type declaration inside vector<...>");
      match('>');
      return true;
    case TokenId::Stream:
    case TokenId::ServerStream:
    case TokenId::ClientStream:
    case TokenId::BidiStream: {
      flush();
      note_keyword(sites, t);
      type = ast<AstStreamDecl>();
      switch (t.id) {
      case TokenId::Stream:
      case TokenId::ServerStream:
        static_cast<AstStreamDecl*>(type)->kind = StreamKind::Server;
        break;
      case TokenId::ClientStream:
        static_cast<AstStreamDecl*>(type)->kind = StreamKind::Client;
        break;
      case TokenId::BidiStream:
        static_cast<AstStreamDecl*>(type)->kind = StreamKind::Bidi;
        break;
      default:
        break;
      }
      match('<');
      if (check(&Parser::one, TokenId::OutDirect))
        static_cast<AstStreamDecl*>(type)->direct = true;
      auto* stream = static_cast<AstStreamDecl*>(type);
      if (stream->kind == StreamKind::Bidi) {
        if (stream->direct)
          throw_error("'direct' is only supported for stream<T> / server_stream<T>");
        if (!check(&Parser::type_decl_collect, std::ref(stream->input_type),
                   std::ref(sites)))
          throw_error("Expected input type declaration inside bidi_stream<In, Out>");
        match(',');
        if (!check(&Parser::type_decl_collect, std::ref(stream->type),
                   std::ref(sites)))
          throw_error("Expected output type declaration inside bidi_stream<In, Out>");
      } else {
        if (stream->kind == StreamKind::Client && stream->direct)
          throw_error("'direct' is not supported for client_stream<T>");
        if (!check(&Parser::type_decl_collect, std::ref(stream->type),
                   std::ref(sites)))
          throw_error("Expected a type declaration inside stream<...>");
      }
      match('>');
      return true;
    }
    case TokenId::String:
      flush();
      type = ast<AstStringDecl>();
      check(&Parser::array_or_vec_decl, std::ref(type));
      return true;
    case TokenId::Void:
      flush();
      type = ast<AstVoidDecl>();
      return true;
    case TokenId::Object:
      flush();
      type = ast<AstObjectDecl>();
      return true;
    case TokenId::Fd:
      flush();
      type = ast<AstFdDecl>();
      return true;
    case TokenId::One: {
      flush(); // consume 'one'
      if (peek() != TokenId::Of)
        throw_error("Expected 'of' after 'one'. Syntax: one of { arm_name: Type; ... }");
      flush(); // consume 'of'
      match('{');
      auto* v = ast<AstVariantDecl>();
      // Use pure peek-chain: arm_tok and ':' stay in the lookahead queue so
      // that type_decl1's flush() consumes them together with the type name.
      // Mixing peek() + match() would corrupt tokens_looked_.
      while (true) {
        Token arm_tok = peek(); // peek arm name or '}'
        if (arm_tok == TokenId::BracketClose) {
          flush(); // commit '}'
          break;
        }
        if (arm_tok != TokenId::Identifier)
          throw_error("Expected identifier as variant arm name");
        if (peek() != TokenId::Colon) // peek ':' while arm_tok is still queued
          throw_error("Expected ':' after variant arm name '" + arm_tok.name + "'");
        AstTypeDecl* arm_type;
        if (!check(&Parser::type_decl, std::ref(arm_type)))
          throw_error("Expected a type for variant arm '" + arm_tok.name + "'");
        // type_decl1 called flush() which consumed arm_tok, ':', and TypeName
        match(';');
        v->arms.push_back({arm_tok.name, arm_type});
      }
      if (v->arms.empty())
        throw_error("Variant 'one of' must have at least one arm");
      type = v;
      return true;
    }
    default:
      return false;
    }
  }

  // field_decl ::= IDENTIFIER '?'? ':' type_decl
  bool field_decl(AstFieldDecl*& field)
  {
    Token field_name;
    AstTypeDecl* type;
    bool optional;

    field_name = peek();
    std::vector<TypeRefSite> type_sites;
    if (!((field_name == TokenId::Identifier ||
           field_name == TokenId::Message || field_name == TokenId::Fd) &&
          maybe(optional, &Parser::one, TokenId::Optional) &&
          peek() == TokenId::Colon &&
          check(&Parser::type_decl_collect, std::ref(type),
                std::ref(type_sites))))
      return false;

    if (field_name == TokenId::Message)
      field_name.name = "message";
    else if (field_name == TokenId::Fd)
      field_name.name = "fd";

    field = ast<AstFieldDecl>();
    field->name = std::move(field_name.name);
    field->doc = std::move(field_name.doc);
    field->type = optional ? ast<AstOptionalDecl>(type) : type;
    field->type_refs = std::move(type_sites);

    // Set position for just the field name token
    SourcePosition start = token_position(field_name);
    SourcePosition end(field_name.line,
                       field_name.col + static_cast<int>(field->name.length()) -
                           1);
    field->range = SourceRange(start, end);
    field->name_range = field->range;

    for (const auto& site : field->type_refs) {
      if (!site.is_keyword && site.range.is_valid()) {
        field->type_ref_range = site.range;
        break;
      }
    }

    return true;
  }

  // arg_decl ::= IDENTIFIER '?'? ':' ('in' | 'out' 'direct'?) type_decl
  bool arg_decl(AstFunctionArgument& arg, Token& start_token)
  {
    Token arg_name = peek();
    bool optional;

    if (!((arg_name == TokenId::Identifier || arg_name == TokenId::Message ||
           arg_name == TokenId::Fd) &&
          maybe(optional, &Parser::one, TokenId::Optional) &&
          peek() == TokenId::Colon))
      return false;

    if (arg_name == TokenId::Message)
      arg_name.name = "message";
    else if (arg_name == TokenId::Fd)
      arg_name.name = "fd";

    // Save start token for position tracking
    start_token = arg_name;

    // Default to 'in' if no modifier specified
    if (check(&Parser::one, TokenId::In))
      arg.modifier = ArgumentModifier::In;
    else if (check(&Parser::one, TokenId::Out))
      arg.modifier = ArgumentModifier::Out;
    else
      arg.modifier = ArgumentModifier::In;  // Default to 'in'

    if (arg.modifier == ArgumentModifier::Out &&
        check(&Parser::one, TokenId::OutDirect)) {
      arg.direct = true;
    }

    AstTypeDecl* type;

    // Do not keep type_refs / type_ref_range from a previous parameter when
    // this stack object is reused. Fundamentals never call note_type_ref, so
    // a leftover range would be indexed as the previous named type.
    arg.type_refs.clear();
    arg.type_ref_range = {};

    if (!check(&Parser::type_decl_collect, std::ref(type),
               std::ref(arg.type_refs)))
      return false;

    arg.name = arg_name.name;
    arg.doc = arg_name.doc;
    arg.type = optional ? ast<AstOptionalDecl>(type) : type;

    for (const auto& site : arg.type_refs) {
      if (!site.is_keyword && site.range.is_valid()) {
        arg.type_ref_range = site.range;
        break;
      }
    }

    return true;
  }

  // version_decl ::= '#' 'version' NUMBER
  bool version_decl(AstStructDecl* s)
  {
    if (!(peek() == TokenId::Hash && peek() == TokenId::Identifier &&
          tokens_.back().name == "version"))
      return false;

    flush();

    auto vn = match(TokenId::Number);

    if (s->version != -1) {
      throw_error("Version already defined for this message/exception. Only one #version directive is allowed per type.");
    }

    s->version = std::atoi(vn.name.c_str());
    return true;
  }

  // Helper for struct parsing
  bool struct_close_tag()
  {
    if (peek() == TokenId::BracketClose) {
      flush();
      return true;
    }
    return false;
  }

  // struct_decl ::= ('message' | 'exception') IDENTIFIER '{' (field_decl ';'
  // | version_decl)* '}'
  bool struct_decl(attributes_t& attr, std::string& doc)
  {
    auto first_tok = peek();
    if (first_tok != TokenId::Message && first_tok != TokenId::Exception)
      return false;

    flush();

    Token name_tok = match(TokenId::Identifier);
    auto s = ast<AstStructDecl>();
    bool is_exception = first_tok == TokenId::Exception;
    s->name = name_tok.name;
    s->doc = std::move(doc);
    set_name_from_token(s, name_tok);
    if (is_exception) {
      s->exception_id = ctx_.next_exception_id();
      ctx_.exceptions.push_back(s);
    } else {
      s->exception_id = -1;
    }

    s->nm = ctx_.nm_cur();

    if (is_exception) {
      auto ex_id = ast<AstFieldDecl>();
      ex_id->name = "__ex_id";
      ex_id->type = ast<AstFundamentalType>(TokenId::UInt32);
      s->fields.push_back(ex_id);
    }

    s->is_builtin = ctx_.is_parsing_builtins();

    match('{');

    while (check(&Parser::struct_close_tag) == false) {
      AstFieldDecl* field;
      if (check(&Parser::field_decl, std::ref(field))) {
        if (contains_fd(field->type))
          throw_error("'fd' can only be a function parameter or return type, not a field of a message or exception");
        s->fields.push_back(field);
        // Variants are never flat — resolve through Optional wrapper too
        AstTypeDecl* ft = field->type;
        if (ft->id == FieldType::Optional)
          ft = static_cast<AstWrapType*>(ft)->type;
        if (ft->id == FieldType::Variant)
          s->flat = false;
        else
          s->flat &= is_flat(field->type);
        match(';');
      } else if (check(&Parser::version_decl, s)) {
        // ok
      } else {
        throw_error("Expected field declaration or '}'. Field syntax: fieldName: Type");
      }
    }

    calc_struct_size_align(s);

    // Set position range for the struct declaration
    set_node_position(s, name_tok);

    // Before emitting the struct, register and emit any anonymous inline
    // variants so their type names are available.
    for (auto* f : s->fields) {
      AstTypeDecl* t = f->type;
      if (t->id == FieldType::Optional)
        t = static_cast<AstWrapType*>(t)->type;
      if (t->id == FieldType::Variant) {
        auto* v = cvar(t);
        if (v->name.empty()) {
          v->name = s->name + "_" + f->name;
          v->nm = s->nm;
          auto result = ctx_.nm_cur()->add(v->name, v);
          if (!result) {
            throw_error(result.error());
          }
          builder_.emit(&builders::Builder::emit_variant, v);
        }
      }
    }

    builder_.emit((!s->is_exception() ? &builders::Builder::emit_struct
                                      : &builders::Builder::emit_exception),
                  s);

    auto result = ctx_.nm_cur()->add(s->name, s);
    if (!result) {
      throw_error(result.error());
    }

    for (const auto& a : attr) {
      if (a.first == "force_helpers" && a.second == "1")
        ctx_.mark_struct_as_having_helpers(s);
      else
        throw_error("Unknown attribute: " + a.first + " for struct " + s->name);
    }


    return true;
  }

  // const_decl ::= 'const' IDENTIFIER '=' NUMBER ';'
  bool const_decl()
  {
    if (peek() != TokenId::Const)
      return false;
    flush();
    auto var_name = match(TokenId::Identifier);
    match('=');
    auto var_value = parse_number(match(TokenId::Number));
    match(';');
    builder_.emit(&builders::Builder::emit_constant, var_name.name, &var_value);
    ctx_.nm_cur()->add_constant(std::move(var_name.name), std::move(var_value));
    return true;
  }

  // module_decl ::= 'module' (IDENTIFIER '.')* IDENTIFIER ';'
  bool module_decl()
  {
    if (peek() != TokenId::Module)
      return false;

    // Option 4: Module is only allowed in main file, not in imports
    if (ctx_.is_in_import()) {
      auto tok = peek();
      throw_error("Module declaration not allowed in imported files. Only the main file can declare a module.");
    }

    flush();

    Token tok;
    std::vector<std::string> module_parts;
    for (tok = peek(); tok == TokenId::Identifier || tok == '.'; tok = peek()) {
      flush();
      if (tok == TokenId::Identifier)
        module_parts.push_back(std::move(tok.name));
    }

    if (tok == '.')
      throw_error("Expected module name after '.'. Module names cannot end with a dot.");

    if (tok != TokenId::Semicolon)
      throw_error("Expected ';' at the end of module declaration. Example: module my.package.name;");

    if (module_parts.empty())
      throw_error("Expected module name. Example: module my.package.name;");

    flush();

    ctx_.set_module_name(std::move(module_parts));
    return true;
  }

  // namespace_decl ::= 'namespace' IDENTIFIER '{' stmt_decl* '}'
  bool namespace_decl()
  {
    if (peek() != TokenId::Namespace)
      return false;
    flush();

    auto name = match(TokenId::Identifier);
    match('{');
    ctx_.push_namespace(std::move(name.name));

    builder_.emit(&builders::Builder::emit_namespace_begin);

    for (;;) {
      if (check(&Parser::one, TokenId::BracketClose)) {
        builder_.emit(&builders::Builder::emit_namespace_end);
        ctx_.pop_namespace();
        break;
      }
      if (!check(&Parser::stmt_decl)) {
        throw_error("Expected statement declaration inside namespace. Valid statements: interface, message, exception, enum, alias, const, or nested namespace.");
      }
    }
    return true;
  }

  // import_decl ::= 'import' STRING ';'
  bool import_decl()
  {
    auto import_tok = peek();
    if (import_tok != TokenId::Import)
      return false;

    flush();

    auto import_path_tok = match(TokenId::QuotedString);
    match(';');

    // Create import AST node
    auto* import = ast<AstImportDecl>();
    import->import_path = import_path_tok.name;
    import->import_line = import_tok.line;
    import->import_col = import_tok.col;
    import->path_start_line = import_path_tok.line;
    import->path_start_col = import_path_tok.col;
    import->path_end_col = import_path_tok.col +
                           (int)import_path_tok.name.length() +
                           2; // +2 for quotes

    // Use injected resolver to resolve import path
    auto resolved = import_resolver_.resolve_import(import->import_path,
                                                    ctx_.get_file_path());

    if (resolved) {
      import->resolved_path = *resolved;
      import->resolved = true;

      // Check if we should parse this import (depends on resolver
      // strategy)
      if (import_resolver_.should_parse_import(*resolved)) {
        // Parse the imported file
        try {
          // Push file context - tracks that we're now in an import
          FileContextGuard guard(ctx_, *resolved);

          // Create a new lexer for the imported file
          Lexer import_lexer(lex_.get_source_provider(), ctx_);

          // Create a new parser for the imported file
          // Reuse same builder, import_resolver, and error_handler
          Parser import_parser(import_lexer, ctx_, builder_, import_resolver_,
                               error_handler_);

          // Parse the imported file
          import_parser.parse();

          // FileContextGuard destructor automatically pops file
          // context
        } catch (const parser_error& e) {
          import->resolved = false;
          import->error_message =
              std::string("Error parsing imported file: ") + e.what();

          // Re-throw or handle based on error recovery mode
          if (!error_handler_.should_continue_after_error()) {
            throw;
          }
          error_handler_.handle_error(e);
        }
      }
    } else {
      import->resolved = false;
      import->error_message = "Cannot resolve import path";

      // Report error through error handler
      error_handler_.handle_error(parser_error(
          ctx_.current_file_path(), import_tok.line, import_tok.col,
          "Cannot resolve import: " + import->import_path));
    }

    ctx_.imports.push_back(import);

    return true;
  }
  // clang-format off
  // function_decl ::= type_decl IDENTIFIER '(' (arg_decl (',' arg_decl)*)? ')' (';' | 'raises' '(' IDENTIFIER (',' IDENTIFIER)* ')' ';')
  // clang-format on
  bool function_decl(AstFunctionDecl*& f)
  {
    AstTypeDecl* ret_type = nullptr;
    std::vector<TypeRefSite> ret_sites;
    Token start_tok;
    {
      PeekGuard pg(*this);
      start_tok = peek(); // Capture starting position (return type token)
    }
    if (!check(&Parser::type_decl_collect, std::ref(ret_type),
               std::ref(ret_sites)))
      return false;

    f = ast<AstFunctionDecl>();
    f->doc = std::move(start_tok.doc);
    f->ret_value = ret_type;
    f->ret_type_refs = std::move(ret_sites);
    f->is_async = false;
    f->is_stream = false;
    auto name_tok = match(TokenId::Identifier);
    f->name = name_tok.name;
    set_name_from_token(f, name_tok);

    match('(');

    if (check(&Parser::one, TokenId::RoundBracketClose) == false) {
      for (;;) {
        // Construct a fresh argument each iteration. After std::move the
        // previous arg, type_ref_range (a POD) is copied, not cleared, so a
        // later fundamental parameter would inherit the previous named type's
        // span.
        AstFunctionArgument arg;
        Token arg_start;
        if (!check(&Parser::arg_decl, std::ref(arg), std::ref(arg_start))) {
          throw_error("Expected argument declaration. Syntax: name: Type or name out: Type");
        }
        auto* arg_ptr = ast<AstFunctionArgument>(std::move(arg));
        // Set position for just the argument name
        SourcePosition start = token_position(arg_start);
        SourcePosition end(arg_start.line,
                           arg_start.col +
                               static_cast<int>(arg_ptr->name.length()) - 1);
        arg_ptr->range = SourceRange(start, end);
        arg_ptr->name_range = arg_ptr->range;

        f->args.push_back(arg_ptr);
        if (check(&Parser::one, TokenId::RoundBracketClose))
          break;
        match(',');
      }
    }

    if (ret_type->id == FieldType::Stream) {
      auto* stream = static_cast<AstStreamDecl*>(ret_type);
      if (stream->kind == StreamKind::Client)
        throw_error("client_stream<T> is only allowed as an input parameter");
      f->is_stream = true;
      f->stream_kind = stream->kind;
      f->stream_decl = stream;
    }

    for (size_t i = 0; i < f->args.size(); ++i) {
      auto* arg_ptr = f->args[i];
      if (arg_ptr->type->id != FieldType::Stream)
        continue;

      auto* stream = static_cast<AstStreamDecl*>(arg_ptr->type);
      if (stream->kind != StreamKind::Client)
        throw_error("Only client_stream<T> is allowed as a function parameter");
      if (arg_ptr->modifier != ArgumentModifier::In)
        throw_error("client_stream<T> must be declared as an input parameter");
      if (i + 1 != f->args.size())
        throw_error("client_stream<T> must be the last parameter");
      if (f->stream_decl)
        throw_error("Only one streaming channel is allowed per method");
      if (!f->is_void())
        throw_error("client_stream<T> methods must return void in the current runtime");

      f->is_stream = true;
      f->stream_kind = stream->kind;
      f->stream_decl = stream;
      f->stream_arg = arg_ptr;
    }

    // 'fd' travels beside the message rather than in it, so it can only be
    // a whole argument or the whole return value — never inside another type.
    auto check_fd = [&](AstTypeDecl* type, bool direct) {
      if (!contains_fd(type))
        return;
      if (type->id != FieldType::Fd)
        throw_error("'fd' cannot be optional or part of another type; use it as a parameter or return type on its own");
      if (direct)
        throw_error("'direct' is not supported for fd");
      if (f->is_stream)
        throw_error("'fd' is not supported in streaming methods");
      f->uses_fd = true;
    };
    check_fd(ret_type, false);
    for (auto* arg_ptr : f->args)
      check_fd(arg_ptr->type, arg_ptr->direct);

    auto tok = peek();

    if (tok == TokenId::Semicolon) {
      flush();
    } else if (tok == TokenId::Raises) {
      flush();
      match('(');

      for (;;) {
        auto ex_tok = match(TokenId::Identifier);
        auto type = ctx_.nm_cur()->find_type(ex_tok.name, false);
        if (!type)
          throw_error("Unknown exception type. The type specified in 'raises(...)' must be defined as an exception.");
        note_type_ref(f->ret_type_refs, type, ex_tok);

        if (type->id != FieldType::Struct || !cflat(type)->is_exception()) {
          throw_error("Type is not an exception. Use 'exception TypeName { ... }' to define an exception type.");
        }

        auto* ex = cflat(type);
        if (std::find(f->exceptions.begin(), f->exceptions.end(), ex) ==
            f->exceptions.end()) {
          f->exceptions.push_back(ex);
          if (!f->ex)
            f->ex = ex;
        }

        if (check(&Parser::one, TokenId::RoundBracketClose))
          break;

        match(',');
      }

      match(';');
    } else {
      throw_unexpected_token(tok);
    }

    // Set position for the function declaration
    set_node_position(f, start_tok);

    return true;
  }

  // attributes_decl ::= '[' (IDENTIFIER ('=' (IDENTIFIER | NUMBER))?)? ']'
  // attributes_decl?
  bool attributes_decl(
      boost::container::small_vector<std::pair<std::string, std::string>, 2>&
          attr)
  {
    if (peek() != '[')
      return false;
    flush();

    {
      PeekGuard pg(*this);
      if (peek() == ']') {
        pg.flush();
        goto attributes_decl_next;
      }
    }

    {
      PeekGuard pg(*this);

      if (auto attribute = peek(); attribute == TokenId::Identifier) {
        pg.flush();

        // Check if there's an '=' for value, or just a flag attribute
        PeekGuard pg2(*this);
        if (peek() == '=') {
          pg2.flush();
          Token value = peek();
          if (!(value == TokenId::Identifier || value == TokenId::Number)) {
            throw_error("Expected attribute value (identifier or number). Syntax: [name = value]");
          }
          flush();
          match(']');
          attr.emplace_back(attribute.name, value.name);
        } else {
          // Boolean flag attribute (no value means "1")
          match(']');
          attr.emplace_back(attribute.name, "1");
        }

        goto attributes_decl_next;
      }
    }

    throw_unexpected_token(peek());

  attributes_decl_next:
    check(&Parser::attributes_decl, std::ref(attr));

    return true;
  }

  // interface_decl ::= 'interface' IDENTIFIER (':' IDENTIFIER (','
  // IDENTIFIER)*)? '{' function_decl* '}'
  bool interface_decl(attributes_t& attr, std::string& doc)
  {
    auto start_tok = peek();
    if (start_tok != TokenId::Interface)
      return false;
    flush();

    auto ifs = ast<AstInterfaceDecl>();
    auto name_tok = match(TokenId::Identifier);
    ifs->name = name_tok.name;
    ifs->doc = std::move(doc);
    set_name_from_token(ifs, name_tok);

    for (const auto& a : attr) {
      if (a.first == "trusted")
        ifs->trusted = (a.second == "1");
      else
        throw_error("Unknown attribute: " + a.first + " for interface " + ifs->name);
      // other attributes...
    }

    {
      PeekGuard pg(*this);
      if (peek() == TokenId::Colon) {
        pg.flush();

        for (;;) {
          auto name = match(TokenId::Identifier).name;
          if (auto type = ctx_.nm_cur()->find_type(name, false);
              type && type->id == FieldType::Interface) {
            ifs->plist.push_back(cifs(type));
          } else {
            throw_error("Unknown interface '" + name + "'. Make sure the interface is defined before being used as a base interface.");
          }
          {
            PeekGuard pg(*this);
            if (peek() == TokenId::Comma) {
              pg.flush();
            } else {
              break;
            }
          }
        }
      }
    }

    match('{');

    AstFunctionDecl* f;
    for (;;) {
      if (check(&Parser::one, TokenId::BracketClose))
        break;

      std::string fn_doc;
      {
        PeekGuard pg(*this);
        fn_doc = peek().doc;
      }

      // Check for function-level attributes like [unreliable]
      attributes_t fn_attr;
      check(&Parser::attributes_decl, std::ref(fn_attr));

      if (check(&Parser::function_decl, std::ref(f))) {
        if (!fn_attr.empty())
          f->doc = std::move(fn_doc);
        // Apply function-level attributes
        for (const auto& a : fn_attr) {
          if (a.first == "unreliable")
            f->is_reliable = !(a.second.empty() || a.second == "1");
          else if (a.first == "coroutine")
            f->is_coroutine = a.second.empty() || a.second == "1";
          else
            throw_error("Unknown attribute: " + a.first + " for function " +
                        f->name);
        }

        if (f->is_coroutine) {
          if (f->is_stream)
            throw_error("Function '" + f->name +
                        "' marked [coroutine] cannot be a stream: stream methods "
                        "already run as coroutines");
          if (!f->is_reliable)
            throw_error("Function '" + f->name +
                        "' cannot be both [coroutine] and [unreliable]");
          for (auto& arg : f->args) {
            if (arg->modifier == ArgumentModifier::Out)
              throw_error("Function '" + f->name +
                          "' marked [coroutine] cannot have out parameters: "
                          "use its return value");
            if (arg->type->id == FieldType::Fd)
              throw_error("Function '" + f->name +
                          "' marked [coroutine] cannot take a file descriptor");
          }
          if (f->ret_value && f->ret_value->id == FieldType::Fd)
            throw_error("Function '" + f->name +
                        "' marked [coroutine] cannot return a file descriptor");
        }

        // [unreliable] = client fire-and-forget (no reply waiter) for RPC, or
        // best-effort stream delivery (QUIC DATAGRAM). Non-stream methods must
        // be void with only `in` arguments and no raises — the client never
        // waits for Success / Exception / out params.
        if (!f->is_stream && !f->is_reliable) {
          if (!f->is_void())
            throw_error("Function '" + f->name +
                        "' marked [unreliable] must return void "
                        "(client never waits for a reply)");
          for (auto& arg : f->args) {
            if (arg->modifier == ArgumentModifier::Out)
              throw_error("Function '" + f->name +
                          "' marked [unreliable] cannot have out parameters "
                          "(client never waits for a reply)");
          }
        }
        if (f->is_throwing() && !f->is_reliable)
          throw_error("Function '" + f->name +
                      "' marked [unreliable] cannot raise exceptions "
                      "(client never waits for a reply)");

        ifs->fns.emplace_back(f);
        continue;
      }
      throw_error("Expected function declaration or '}'. Function syntax: functionName(...): ReturnType;");
    }

    for (uint16_t idx = 0; idx < ifs->fns.size(); ++idx) {
      ifs->fns[idx]->idx = idx;
    }

    // Set position range for the interface declaration
    set_node_position(ifs, start_tok);

    ctx_.interfaces.push_back(ifs);

    auto result = ctx_.nm_cur()->add(ifs->name, ifs);
    if (!result) {
      throw_error(result.error());
    }

    if (!lsp_mode_)
      builder_.generate_argument_structs(ifs);
    builder_.emit(&builders::Builder::emit_interface, ifs);

    return true;
  }

  // one ::= TOKEN_ID (helper to match a single token)
  bool one(TokenId id)
  {
    if (peek() == id) {
      flush();
      return true;
    }
    return false;
  }

  bool one1(TokenId id, Token& tok)
  {
    if ((tok = peek()) == id) {
      flush();
      return true;
    }
    return false;
  }

  // eof ::= EOF
  bool eof()
  {
    if (peek() == TokenId::Eof) {
      flush();
      return (done_ = true);
    }
    return false;
  }

  // alias_decl ::= 'alias' IDENTIFIER '=' type_decl ';'
  //             | 'alias' IDENTIFIER '=' 'one' 'of' '{' arm_decl* '}' ';'
  bool alias_decl()
  {
    Token start_tok;
    Token left;

    if (!((start_tok = peek()) == TokenId::Alias &&
          (left = peek()) == TokenId::Identifier &&
          peek() == TokenId::Assignment)) {
      return false;
    }

    AstTypeDecl* right;
    if (!check(&Parser::type_decl, std::ref(right))) {
      throw_error("Expected a type declaration after 'alias'. Example: alias MyInt = u32;");
    }
    if (contains_fd(right))
      throw_error("'fd' can only be a function parameter or return type, not part of an alias");

    // If the RHS is a variant ('one of { ... }'), register it directly as a
    // named type rather than wrapping it in an AstAliasDecl.
    if (right->id == FieldType::Variant) {
      auto* v = cvar(right);
      v->name = left.name;
      v->doc = std::move(start_tok.doc);
      v->nm = ctx_.nm_cur();
      set_node_position(v, start_tok);
      set_name_from_token(v, left);
      auto result = ctx_.nm_cur()->add(v->name, v);
      if (!result) {
        throw_error(result.error());
      }
      builder_.emit(&builders::Builder::emit_variant, v);
      return true;
    }

    auto a = ast<AstAliasDecl>(std::string(left.name), ctx_.nm_cur(), right);
    a->doc = std::move(start_tok.doc);
    set_name_from_token(a, left);

    // Set position for the using declaration
    set_node_position(a, start_tok);

    auto result = ctx_.nm_cur()->add(a->name, a);
    if (!result) {
      throw_error(result.error());
    }

    builder_.emit(&builders::Builder::emit_using, a);

    return true;
  }

  // enum_decl ::= 'enum' IDENTIFIER (':' fundamental_type)? '{' enum_item
  // (',' enum_item)* '}' enum_item ::= IDENTIFIER ('=' NUMBER)?
  bool enum_decl()
  {
    auto start_tok = peek();
    if (start_tok != TokenId::Enum)
      return false;
    flush();

    auto e = ast<AstEnumDecl>();
    e->doc = std::move(start_tok.doc);

    auto enum_name_tok = match(TokenId::Identifier);
    set_name_from_token(e, enum_name_tok);
    e->name = std::move(enum_name_tok.name);
    e->token_id = TokenId::UInt32;
    e->nm = ctx_.nm_cur();

    {
      PeekGuard g(*this);
      Token tok = peek();
      if (tok == TokenId::Colon) {
        tok = peek();
        if (tok.is_fundamental_type() == false || tok == TokenId::Float32 ||
            tok == TokenId::Float64 || tok == TokenId::Boolean) {
          throw_error("Expected an integer type for enum. Valid types: i8, u8, i16, u16, i32, u32, i64, u64");
        }
        e->token_id = tok.id;
        g.flush();
      }
    }

    const int max_size = get_fundamental_size(e->token_id);

    match('{');

    Token tok;
    int64_t ix = 0;

    while ((tok = peek()) != TokenId::BracketClose) {
      if (tok.id != TokenId::Identifier)
        throw_error("Unexpected token '" + tok.name + '\'');

      auto item_range = range_from_token(tok);
      auto name = std::move(tok.name);
      e->item_docs.push_back(std::move(tok.doc));

      tok = peek();

      if (tok.id == TokenId::Assignment) {
        flush();
        auto n = parse_number(match(TokenId::Number));
        n.max_size = max_size;

        if (!std::holds_alternative<std::int64_t>(n.value)) {
          throw_error("Floating types are not allowed.");
        }

        // explicit
        e->items.emplace_back(std::move(name),
                              std::pair<AstNumber, bool>{n, true});
        e->item_name_ranges.push_back(item_range);

        ix = std::get<std::int64_t>(n.value) + 1;
        tok = peek();
      } else {
        // implicit
        e->items.emplace_back(std::move(name),
                              std::pair<AstNumber, bool>{ix, 0});
        e->item_name_ranges.push_back(item_range);
        ix++;
      }

      if (tok == TokenId::BracketClose)
        break;

      if (tok != TokenId::Comma)
        throw_error("Unexpected token '" + tok.name + '\'');

      flush();
    }

    flush();

    // Set position range for the enum declaration
    set_node_position(e, start_tok);

    auto result = ctx_.nm_cur()->add(e->name, e);
    if (!result) {
      throw_error(result.error());
    }

    ctx_.record_enum_declaration();
    builder_.emit(&builders::Builder::emit_enum, e);

    return true;
  }

  // Helper to parse declarations that can have attributes
  bool something_that_could_have_attributes()
  {
    // The doc block sits above the attribute list when there is one, so read
    // it off the first token before the attributes are consumed.
    std::string doc;
    {
      PeekGuard pg(*this);
      doc = peek().doc;
    }

    attributes_t attr;
    check(&Parser::attributes_decl, std::ref(attr));

    return check(&Parser::interface_decl, std::ref(attr), std::ref(doc)) ||
           check(&Parser::struct_decl, std::ref(attr), std::ref(doc));
  }

  // stmt_decl ::= const_decl | namespace_decl | attributes_decl?
  // (interface_decl | struct_decl) | enum_decl | alias_decl | module_decl |
  // ';'
  bool stmt_decl()
  {
    auto check_other_declaration = [this](auto declaration) {
      if (!check(declaration))
        return false;
      ctx_.record_other_declaration();
      return true;
    };

    return check_other_declaration(&Parser::import_decl) ||
           check_other_declaration(&Parser::const_decl) ||
           check(&Parser::namespace_decl) ||
           check_other_declaration(&Parser::something_that_could_have_attributes) ||
           check(&Parser::enum_decl) ||
           check_other_declaration(&Parser::alias_decl) ||
           check(&Parser::module_decl) ||
           check(&Parser::one, TokenId::Semicolon);
  }

  // Error recovery support
  void record_error(const parser_error& e)
  {
    error_handler_.handle_error(e);
    panic_mode_ = true;
  }

  void synchronize()
  {
    // Skip tokens until we find a synchronization point
    // Good sync points: semicolon, closing brace, namespace, interface,
    // struct
    panic_mode_ = false;
    flush();

    while (true) {
      Token t;
      if (tokens_.size() == 0) {
        t = lex_.tok();
      } else {
        t = tokens_.pop_front();
      }

      // Synchronization points - safe places to resume parsing
      if (t == TokenId::Semicolon || t == TokenId::BracketClose ||
          t == TokenId::Eof) {
        break;
      }

      // Look ahead - if next token is a statement starter, stop here
      Token next = peek();
      if (next == TokenId::Namespace || next == TokenId::Interface ||
          next == TokenId::Message || next == TokenId::Exception ||
          next == TokenId::Enum || next == TokenId::Alias ||
          next == TokenId::Const || next == '[') { // Attributes
        break;
      }
      flush();
    }
  }

  // Wrapper to handle errors with recovery
  template <typename Fn> bool try_parse(Fn&& fn, const char* error_msg)
  {
    if (!error_handler_.should_continue_after_error()) {
      return fn();
    }

    try {
      return fn();
    } catch (parser_error& e) {
      record_error(e);
      synchronize();
      return false;
    } catch (lexical_error& e) {
      record_error(
          parser_error(ctx_.current_file_path(), e.line, e.col, e.what()));
      synchronize();
      return false;
    }
  }

public:
  // Single constructor - dependencies injected
  Parser(Lexer& lex,
         Context& ctx,
         builders::BuildGroup& builder,
         IImportResolver& import_resolver,
         IErrorHandler& error_handler,
         bool lsp_mode = false)
      : lex_(lex)
      , ctx_(ctx)
      , builder_(builder)
      , import_resolver_(import_resolver)
      , error_handler_(error_handler)
      , lsp_mode_(lsp_mode)
  {
  }

  void parse() override
  {
    if (!error_handler_.should_continue_after_error()) {
      // Original behavior - throw on first error
      while (!done_) {
        if (!(check(&Parser::stmt_decl) || check(&Parser::eof))) {
          throw_error("Expected a declaration or end of file. Valid declarations: interface, message, exception, enum, alias, const, namespace, module, or import.");
        }
      }
    } else {
      // Error recovery mode - collect all errors
      while (!done_) {
        try_parse(
            [this]() {
              if (check(&Parser::stmt_decl) || check(&Parser::eof)) {
                return true;
              }
              throw_error("Expected a declaration or end of file. Valid declarations: interface, message, exception, enum, alias, const, namespace, module, or import.");
              return false;
            },
            "Statement parsing failed");
      }
    }
  }
};

// Parse into existing context. Always resets first so edits cannot leave a
// stale AST / symbol table behind (which previously produced immediate
// "Type redefinition" errors on the next keystroke).
bool parse_for_lsp(Context& ctx,
                   ISourceProvider& source,
                   std::vector<ParseError>& errors)
{
  errors.clear();
  ctx.reset();

  if (!ctx.is_nprpc_base()) {
    load_builtins(ctx);
  }

  try {
    builders::BuildGroup builder(&ctx);
    LspImportResolver import_resolver;
    // Mark the current file as already-being-parsed so a circular import
    // cannot re-enter it and produce type redefinitions.
    import_resolver.should_parse_import(ctx.get_file_path());
    LspErrorHandler error_handler;
    Lexer lexer(source, ctx);
    Parser parser(lexer, ctx, builder, import_resolver, error_handler, true);

    parser.parse();

    for (const auto& e : error_handler.get_errors()) {
      ParseError err;
      err.line = e.line;
      err.col = e.col;
      err.message = e.what();
      errors.push_back(err);
    }

    return error_handler.get_errors().empty();
  } catch (const std::exception& e) {
    ParseError err;
    err.line = 1;
    err.col = 1;
    err.message = std::string("Unexpected error: ") + e.what();
    errors.push_back(err);
    return false;
  }
}

bool parse_for_lsp(Context& ctx,
                   const std::string& content,
                   std::vector<ParseError>& errors)
{
  InMemorySourceProvider source(content);
  return parse_for_lsp(ctx, source, errors);
}

// Parse string content for testing purposes
bool parse_string_for_testing(const std::string& content,
                              std::vector<ParseError>& errors)
{
  Context ctx;
  return parse_for_lsp(ctx, content, errors);
}

// ParserFactory implementation
std::tuple<std::unique_ptr<FileSystemSourceProvider>,
           std::unique_ptr<CompilerImportResolver>,
           std::unique_ptr<CompilerErrorHandler>,
           std::unique_ptr<ILexer>,
           std::unique_ptr<IParser>>
ParserFactory::create_compiler_parser(Context& ctx,
                                      builders::BuildGroup& builder)
{
  auto source_provider = std::make_unique<FileSystemSourceProvider>();
  auto import_resolver = std::make_unique<CompilerImportResolver>();
  auto error_handler = std::make_unique<CompilerErrorHandler>();

  auto lexer = std::make_unique<Lexer>(*source_provider, ctx);
  auto parser = std::make_unique<Parser>(*lexer, ctx, builder, *import_resolver,
                                         *error_handler, false);

  return {std::move(source_provider), std::move(import_resolver),
          std::move(error_handler), std::move(lexer), std::move(parser)};
}

std::tuple<std::shared_ptr<LspSourceProvider>,
           std::unique_ptr<LspImportResolver>,
           std::unique_ptr<LspErrorHandler>,
           std::unique_ptr<ILexer>,
           std::unique_ptr<IParser>>
ParserFactory::create_lsp_parser(
    Context& ctx,
    builders::BuildGroup& builder,
    std::shared_ptr<LspSourceProvider> source_provider)
{
  if (!source_provider) {
    source_provider = std::make_shared<LspSourceProvider>();
  }

  auto import_resolver = std::make_unique<LspImportResolver>();
  auto error_handler = std::make_unique<LspErrorHandler>();

  auto lexer = std::make_unique<Lexer>(*source_provider, ctx);
  auto parser = std::make_unique<Parser>(*lexer, ctx, builder, *import_resolver,
                                         *error_handler, true);

  return {source_provider, std::move(import_resolver), std::move(error_handler),
          std::move(lexer), std::move(parser)};
}

std::tuple<std::shared_ptr<InMemorySourceProvider>,
           std::unique_ptr<LspImportResolver>,
           std::unique_ptr<LspErrorHandler>,
           std::unique_ptr<ILexer>,
           std::unique_ptr<IParser>>
ParserFactory::create_test_parser(Context& ctx,
                                  builders::BuildGroup& builder,
                                  const std::string& content)
{
  auto source_provider = std::make_shared<InMemorySourceProvider>(content);

  auto import_resolver = std::make_unique<LspImportResolver>();
  auto error_handler = std::make_unique<LspErrorHandler>();

  auto lexer = std::make_unique<Lexer>(*source_provider, ctx);
  auto parser = std::make_unique<Parser>(*lexer, ctx, builder, *import_resolver,
                                         *error_handler, false);

  return {source_provider, std::move(import_resolver), std::move(error_handler),
          std::move(lexer), std::move(parser)};
}

} // namespace npidl
