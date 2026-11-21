// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#include "schema_hash.hpp"
#include "swift_builder.hpp"
#include "utils.hpp"
#include <algorithm>
#include <cassert>
#include <cctype>
#include <iostream>
#include <fstream>
#include <set>

namespace npidl::builders {

namespace {
bool is_integral(TokenId id)
{
  return id == TokenId::Int8 || id == TokenId::UInt8 ||
         id == TokenId::Int16 || id == TokenId::UInt16 ||
         id == TokenId::Int32 || id == TokenId::UInt32 ||
         id == TokenId::Int64 || id == TokenId::UInt64;
}

bool is_floating_point(TokenId id)
{
  return id == TokenId::Float32 || id == TokenId::Float64;
}

// Check if type needs marshalling (complex type)
bool needs_marshalling(AstTypeDecl* type) {
  return type->id == FieldType::Struct || 
         type->id == FieldType::String ||
         type->id == FieldType::Vector ||
         type->id == FieldType::Array;
}

std::string make_safety_check_name(AstStructDecl* s) {
  auto name = s->get_function_struct_id();
  for (auto& ch : name) {
    if (!std::isalnum(static_cast<unsigned char>(ch)))
      ch = '_';
  }
  return name;
}
} // anonymous namespace

static std::string make_unique_variable_name(const std::string& base) {
  static int counter = 0;
  return base + std::to_string(counter++);
}

SwiftBuilder::SwiftBuilder(Context* ctx, std::filesystem::path out_dir)
    : Builder(ctx)
    , out_dir_(std::move(out_dir))
{
}

std::ostream& operator<<(std::ostream& os, const SwiftBuilder::_ns& ns)
{
  int level = Namespace::substract(ns.builder.ctx_->nm_cur(), ns.nm);
  const auto path = ns.nm->construct_path(".", level);
  if (path.size() == 0 || (path.size() == 1 && path[0] == '.')) {
    return os;
  }

  return os << path << '.';
}

SwiftBuilder::_ns SwiftBuilder::ns(Namespace* nm) const
{
  return {*this, nm};
}

std::string SwiftBuilder::swift_type_name(const std::string& name) const
{
  // Convert C++ naming to Swift (PascalCase)
  // Already assumes PascalCase from IDL
  return name;
}

std::string SwiftBuilder::swift_method_name(const std::string& name) const
{
  // Convert to camelCase for Swift methods
  if (name.empty())
    return name;
  std::string result = name;
  result[0] = std::tolower(result[0]);
  return result;
}

void SwiftBuilder::emit_fundamental_type(TokenId id, std::ostream& os)
{
  switch (id) {
  case TokenId::Boolean:
    os << "Bool";
    break;
  case TokenId::Int8:
    os << "Int8";
    break;
  case TokenId::UInt8:
    os << "UInt8";
    break;
  case TokenId::Int16:
    os << "Int16";
    break;
  case TokenId::UInt16:
    os << "UInt16";
    break;
  case TokenId::Int32:
    os << "Int32";
    break;
  case TokenId::UInt32:
    os << "UInt32";
    break;
  case TokenId::Int64:
    os << "Int64";
    break;
  case TokenId::UInt64:
    os << "UInt64";
    break;
  case TokenId::Float32:
    os << "Float";
    break;
  case TokenId::Float64:
    os << "Double";
    break;
  default:
    assert(false && "Unknown fundamental type");
  }
}

void SwiftBuilder::emit_type(AstTypeDecl* type, std::ostream& os)
{
  switch (type->id) {
  case FieldType::Fundamental:
    emit_fundamental_type(cft(type)->token_id, os);
    break;
  case FieldType::Struct:
    os << ns(cflat(type)->nm) << swift_type_name(cflat(type)->name);
    break;
  case FieldType::Vector:
  case FieldType::Array:
    os << "[";
    emit_type(cwt(type)->type, os);
    os << "]";
    break;
  case FieldType::String:
    os << "String";
    break;
  case FieldType::Void:
    // Swift uses Void or ()
    os << "Void";
    break;
  case FieldType::Object:
    os << "NPRPCObject";
    break;
  case FieldType::Alias:
    // In Swift, don't prefix with namespace if it's in the same module
    os << swift_type_name(calias(type)->name);
    break;
  case FieldType::Enum:
    // In Swift, don't prefix with namespace if it's in the same module
    os << swift_type_name(cenum(type)->name);
    break;
  case FieldType::Optional:
    emit_type(cwt(type)->type, os);
    os << "?";
    break;
  case FieldType::Stream:
    // For streams, wrap the inner type in AsyncThrowingStream
    os << "AsyncThrowingStream<";
    emit_type(cwt(type)->type, os);
    os << ", Error>";
    break;
  case FieldType::Variant:
    os << swift_type_name(cvar(type)->name);
    break;
  case FieldType::Fd:
    // In the generated argument structs: the index into the message's
    // descriptors.  The API types are emit_api_type's.
    os << "UInt32";
    break;
  default:
    assert(false && "Unknown type");
  }
}

void SwiftBuilder::emit_api_type(AstTypeDecl* type, std::ostream& os, bool proxy_in)
{
  if (type->id == FieldType::Fd) {
    // A proxy borrows the caller's descriptor (one from C++ included) and
    // sends a duplicate; everywhere else it changes hands.
    os << (proxy_in ? "Int32" : "UniqueFD");
    return;
  }
  emit_type(type, os);
}

void SwiftBuilder::emit_stream_reader_type(AstTypeDecl* type, std::ostream& os)
{
  os << "NPRPCStreamReader<";
  emit_type(type, os);
  os << ">";
}

void SwiftBuilder::emit_stream_writer_type(AstTypeDecl* type, std::ostream& os)
{
  os << "NPRPCStreamWriter<";
  emit_type(type, os);
  os << ">";
}

void SwiftBuilder::emit_stream_bidi_type(AstTypeDecl* write_type,
                                         AstTypeDecl* read_type,
                                         std::ostream& os)
{
  os << "NPRPCBidiStream<";
  emit_type(write_type, os);
  os << ", ";
  emit_type(read_type, os);
  os << ">";
}

void SwiftBuilder::emit_stream_proxy_return_type(AstFunctionDecl* fn,
                                                 std::ostream& os)
{
  auto* stream = fn->stream_decl;
  assert(stream != nullptr);

  switch (fn->stream_kind) {
  case StreamKind::Server:
    emit_stream_reader_type(stream->stream_out_type(), os);
    break;
  case StreamKind::Client:
    emit_stream_writer_type(stream->stream_in_type(), os);
    break;
  case StreamKind::Bidi:
    emit_stream_bidi_type(stream->stream_in_type(), stream->stream_out_type(),
                          os);
    break;
  default:
    assert(false);
  }
}

int SwiftBuilder::estimate_stream_initial_payload_capacity(AstTypeDecl* type) const
{
  if (type->id == FieldType::Alias)
    return estimate_stream_initial_payload_capacity(calias(type)->get_real_type());

  switch (type->id) {
  case FieldType::Fundamental:
    return get_fundamental_size(cft(type)->token_id);
  case FieldType::Enum:
    return sizeof(int32_t);
  case FieldType::String:
    return 128;
  case FieldType::Struct:
    return cflat(type)->size + 128;
  default:
    return 128;
  }
}

void SwiftBuilder::emit_stream_serializer(AstTypeDecl* type, std::ostream& os)
{
  if (type->id == FieldType::Alias) {
    emit_stream_serializer(calias(type)->get_real_type(), os);
    return;
  }

  switch (type->id) {
  case FieldType::Fundamental:
    os << "{ (buffer: FlatBuffer, offset: Int, value: ";
    emit_type(type, os);
    os << ") in NPRPC.marshal_stream_fundamental(buffer: buffer, offset: offset, value: value) }";
    break;
  case FieldType::Enum:
    os << "{ (buffer: FlatBuffer, offset: Int, value: ";
    emit_type(type, os);
    os << ") in NPRPC.marshal_stream_fundamental(buffer: buffer, offset: offset, value: value.rawValue) }";
    break;
  case FieldType::String:
    os << "{ (buffer: FlatBuffer, offset: Int, value: String) in NPRPC.marshal_stream_string(buffer: buffer, offset: offset, value: value) }";
    break;
  case FieldType::Vector: {
    auto* element = cwt(type)->type;
    if (element->id == FieldType::Alias)
      element = calias(element)->get_real_type();
    if (element->id == FieldType::Fundamental) {
      os << "{ (buffer: FlatBuffer, offset: Int, value: ";
      emit_type(type, os);
      os << ") in NPRPC.marshal_stream_fundamental_vector(buffer: buffer, offset: offset, value: value) }";
      break;
    }
    if (element->id == FieldType::Struct) {
      auto* s = cflat(element);
      os << "{ (buffer: FlatBuffer, offset: Int, value: ";
      emit_type(type, os);
      os << ") in NPRPC.marshal_stream_struct(buffer: buffer, offset: offset, rootSize: 8, value: value) { buf, off, elems in NPRPC.marshal_struct_vector(buffer: buf, offset: off, vector: elems, elementSize: "
         << s->size << ", elementAlignment: " << s->align
         << ") { eb, eo, elem in marshal_" << s->name
         << "(buffer: eb, offset: eo, data: elem) } } }";
      break;
    }
    assert(false && "Unsupported Swift stream vector serializer type");
  }
  case FieldType::Array: {
    auto* element = cwt(type)->type;
    auto* arr = car(type);
    if (element->id == FieldType::Alias)
      element = calias(element)->get_real_type();
    if (element->id == FieldType::Fundamental) {
      os << "{ (buffer: FlatBuffer, offset: Int, value: ";
      emit_type(type, os);
      os << ") in precondition(value.count == " << arr->length
         << ", \"Invalid fixed array length\"); NPRPC.marshal_stream_struct(buffer: buffer, offset: offset, rootSize: "
         << arr->length * get_fundamental_size(cft(element)->token_id)
         << ", extraCapacity: 0, value: value) { buf, off, elems in NPRPC.marshal_fundamental_array(buffer: buf, offset: off, array: elems, count: "
         << arr->length << ") } }";
      break;
    }
    if (element->id == FieldType::Struct) {
      auto* s = cflat(element);
      os << "{ (buffer: FlatBuffer, offset: Int, value: ";
      emit_type(type, os);
      os << ") in precondition(value.count == " << arr->length
         << ", \"Invalid fixed array length\"); NPRPC.marshal_stream_struct(buffer: buffer, offset: offset, rootSize: "
         << arr->length * s->size
         << ", extraCapacity: 0, value: value) { buf, off, elems in for i in 0..<" << arr->length
         << " { marshal_" << s->name << "(buffer: buf, offset: off + i * " << s->size
         << ", data: elems[i]) } } }";
      break;
    }
    assert(false && "Unsupported Swift stream array serializer type");
  }
  case FieldType::Struct: {
    auto* s = cflat(type);
    os << "{ (buffer: FlatBuffer, offset: Int, value: ";
    emit_type(type, os);
    os << ") in NPRPC.marshal_stream_struct(buffer: buffer, offset: offset, rootSize: "
       << s->size
       << ", value: value) { buf, off, elem in marshal_"
       << s->name << "(buffer: buf, offset: off, data: elem) } }";
    break;
  }
  default:
    assert(false && "Unsupported Swift stream serializer type");
  }
}

void SwiftBuilder::emit_stream_deserializer(AstTypeDecl* type,
                                            const std::string& endpoint_expr,
                                            std::ostream& os)
{
  if (type->id == FieldType::Alias) {
    emit_stream_deserializer(calias(type)->get_real_type(), endpoint_expr, os);
    return;
  }

  auto it = std::find(payload_safety_types_.begin(), payload_safety_types_.end(), type);
  const auto check_index = std::distance(payload_safety_types_.begin(), it);
  if (it == payload_safety_types_.end())
    payload_safety_types_.push_back(type);
  os << "{ (data: UnsafeRawPointer, size: Int) in "
     << "guard check_payload_" << check_index
     << "(buffer: data, bufferSize: size, offset: 0) else { "
     << "throw NPRPC.BufferError(message: \"Invalid stream payload (malformed data or incompatible IDL contract)\") }; return ";

  switch (type->id) {
  case FieldType::Fundamental:
    os << "data.load(as: ";
    emit_type(type, os);
    os << ".self)";
    break;
  case FieldType::Enum:

    emit_type(type, os);
    os << "(rawValue: data.load(as: ";
    emit_fundamental_type(cenum(type)->token_id, os);
    os << ".self))!";
    break;
  case FieldType::String:
    os << "NPRPC.unmarshal_string(buffer: data, offset: 0)";
    break;
  case FieldType::Vector: {
    auto* element = cwt(type)->type;
    if (element->id == FieldType::Alias)
      element = calias(element)->get_real_type();
    if (element->id == FieldType::Fundamental) {
      os << "NPRPC.unmarshal_stream_fundamental_vector(data: data) as ";
      emit_type(type, os);

      break;
    }
    if (element->id == FieldType::Struct) {
      auto* s = cflat(element);
      os << "NPRPC.unmarshal_struct_vector(buffer: data, offset: 0, elementSize: "
         << s->size << ") { buf, off in unmarshal_" << s->name
         << "(buffer: buf, offset: off) }";
      break;
    }
    assert(false && "Unsupported Swift stream vector deserializer type");
  }
  case FieldType::Array: {
    auto* element = cwt(type)->type;
    auto* arr = car(type);
    if (element->id == FieldType::Alias)
      element = calias(element)->get_real_type();
    if (element->id == FieldType::Fundamental) {
      os << "NPRPC.unmarshal_fundamental_array(buffer: data, offset: 0, count: "
         << arr->length << ") as ";
      emit_type(type, os);

      break;
    }
    if (element->id == FieldType::Struct) {
      auto* s = cflat(element);
      os << "(0..<" << arr->length
         << ").map { i in unmarshal_" << s->name << "(buffer: data, offset: i * " << s->size
         << ") }";
      break;
    }
    assert(false && "Unsupported Swift stream array deserializer type");
  }
  case FieldType::Struct: {
    auto* s = cflat(type);
    const bool needs_endpoint = contains_object(type);

    if (needs_endpoint) {
      os << "try unmarshal_" << s->name << "(buffer: data, offset: 0, endpoint: "
         << endpoint_expr << ")";
    } else {
      os << "unmarshal_" << s->name << "(buffer: data, offset: 0)";
    }

    break;
  }
  default:
    assert(false && "Unsupported Swift stream deserializer type");
  }
  os << " }";
}

void SwiftBuilder::emit_constant(const std::string& name, AstNumber* number)
{
  out << bl() << "public let " << name << ": ";

  if (number->is_decimal()) {
    auto val = number->decimal();
    if (val < 0) {
      out << "Int = " << val;
    } else {
      out << "UInt = " << val;
    }
  } else {
    out << "Double = " << *number;
  }

  out << "\n\n";
}

void SwiftBuilder::emit_field(AstFieldDecl* f, std::ostream& os)
{
  os << bl() << "public var " << f->name << ": ";
  emit_type(f->type, os);
  os << "\n";
}

void SwiftBuilder::emit_struct2(AstStructDecl* s, Target target)
{
  const std::string type_keyword = target == Target::FunctionArgument ? "fileprivate struct" : "public struct";

  if (target != Target::FunctionArgument)
    emit_line_doc(out, block_depth_.indent(), s->doc);
  out << bl() << type_keyword << " " << swift_type_name(s->name);

  if (target == Target::Exception) {
    out << ": NPRPCError";
  } else {
    out << ": Codable, Sendable";
  }

  out << " " << bb();

  // Emit fields with default values to allow var result: StructName declarations
  for (auto field : s->fields) {
    if (target == Target::Exception && field->name == "__ex_id") {
      // Skip __ex_id for exceptions, it's only used for marshalling and should not be part of the public API
      continue;
    }
    if (target != Target::FunctionArgument)
      emit_line_doc(out, block_depth_.indent(), field->doc);
    out << bl() << "public var " << field->name << ": ";
    emit_type(field->type, out);

    // Add default value based on type to allow partial initialization in unmarshal
    auto actual_type = field->type;
    if (actual_type->id == FieldType::Alias) {
      actual_type = calias(actual_type)->get_real_type();
    }

    switch (actual_type->id) {
    case FieldType::Fundamental: {
      auto token = cft(actual_type)->token_id;
      out << " = ";
      if (token == TokenId::Boolean) {
        out << "false";
      } else if (is_floating_point(token)) {
        out << "0.0";
      } else {
        out << "0";  // All integer types
      }
      break;
    }
    case FieldType::String:
      out << " = \"\"";
      break;
    case FieldType::Vector:
    case FieldType::Array:
      out << " = []";
      break;
    case FieldType::Object:
      out << " = NPRPCObject()";
      break;
    case FieldType::Fd:
      out << " = 0";
      break;
    case FieldType::Enum:
      // Use first enum value as default
      out << " = ." << cenum(actual_type)->items.begin()->first;
      break;
    case FieldType::Optional:
      out << " = nil";
      break;
    case FieldType::Struct:
      // Initialize nested struct with its default initializer
      out << " = " << swift_type_name(cflat(actual_type)->name) << "()";
      break;
    case FieldType::Variant: {
      // Use first arm with its default-initialised payload as the default
      auto* v = cvar(actual_type);
      auto& first_arm = v->arms.front();
      auto* arm_type = first_arm.type;
      if (arm_type->id == FieldType::Alias)
        arm_type = calias(arm_type)->get_real_type();
      out << " = ." << first_arm.name << "(";
      if (arm_type->id == FieldType::Struct)
        out << swift_type_name(cflat(arm_type)->name) << "()";
      else if (arm_type->id == FieldType::String)
        out << "\"\"";
      else if (arm_type->id == FieldType::Fundamental)
        out << "0";
      out << ")";
      break;
    }
    default:
      // Other complex types don't get defaults
      break;
    }
    out << "\n";
  }

  // Generate memberwise initializer
  if (!s->fields.empty()) {
    // First, generate no-argument init (for unmarshal)
    out << "\n" << bl() << "public init() {}\n";

    if (s->is_exception() && s->fields.size() == 1) {
      // For exceptions with only __ex_id, we can skip generating the memberwise initializer
      // since it doesn't make sense to initialize an exception with just an ID
    } else {
      // For other structs and exceptions with more fields, generate the memberwise initializer
      // Then, generate memberwise initializer
      out << "\n" << bl() << "public init(";
      bool first = true;
      for (auto field : s->fields) {
        if (target == Target::Exception && field->name == "__ex_id")
          continue;
        if (!first) out << ", ";
        first = false;
        out << field->name << ": ";
        emit_type(field->type, out);
      }
      out << ") " << bb();
      for (auto field : s->fields) {
        if (target == Target::Exception && field->name == "__ex_id")
          continue;
        out << bl() << "self." << field->name << " = " << field->name << "\n";
      }
      out << eb();
    }
  }

  // For exceptions, add the required message property only if not already defined
  if (target == Target::Exception) {
    bool has_message_field = false;
    for (auto field : s->fields) {
      if (field->name == "message") {
        has_message_field = true;
        break;
      }
    }
    if (!has_message_field) {
      out << "\n" << bl() << "public var message: String { \"" << s->name << "\" }\n";
    }
  }

  out << eb() << "\n";
}

void SwiftBuilder::emit_struct(AstStructDecl* s)
{
  emit_struct2(s, Target::Regular);
  emit_marshal_function(s);
  emit_unmarshal_function(s);
}

void SwiftBuilder::emit_exception(AstStructDecl* s)
{
  emit_struct2(s, Target::Exception);
  emit_marshal_function(s);
  emit_unmarshal_function(s);
}

void SwiftBuilder::emit_enum(AstEnumDecl* e)
{
  emit_line_doc(out, block_depth_.indent(), e->doc);
  out << bl() << "public enum " << swift_type_name(e->name) << ": ";
  emit_fundamental_type(e->token_id, out);
  out <<", Codable, Sendable " << bb();

  // Emit cases
  for (size_t i = 0; i < e->items.size(); ++i) {
    const auto& item = e->items[i];
    emit_line_doc(out, block_depth_.indent(), e->item_docs[i]);
    out << bl() << "case " << item.first;
    if (item.second.second) { // has explicit value
      out << " = " << item.second.first;
    }
    out << "\n";
  }

  out << eb() << "\n";
}

void SwiftBuilder::emit_using(AstAliasDecl* u)
{
  emit_line_doc(out, block_depth_.indent(), u->doc);
  out << bl() << "public typealias " << swift_type_name(u->name) << " = ";
  emit_type(u->type, out);
  out << "\n";
}

void SwiftBuilder::emit_variant(AstVariantDecl* v)
{
  const std::string type_name = swift_type_name(v->name);

  // Associated-value enum declaration
  emit_line_doc(out, block_depth_.indent(), v->doc);
  out << bl() << "public enum " << type_name << ": Codable, Sendable " << bb();
  for (auto& arm : v->arms) {
    out << bl() << "case " << arm.name << "(";
    emit_type(arm.type, out);
    out << ")\n";
  }
  out << eb() << "\n";

  // Marshal function
  // Wire layout: UInt32 discriminant (offset+0) + UInt32 arm_offset (offset+4)
  out << "\n// MARK: - Marshal " << type_name << "\n";
  out << bl() << "public func marshal_" << v->name
      << "(buffer: FlatBuffer, offset: Int, data: " << type_name << ") " << bb();
  out << bl() << "switch data " << bb();
  for (size_t i = 0; i < v->arms.size(); ++i) {
    auto& arm = v->arms[i];
    auto* atype = arm.type;
    if (atype->id == FieldType::Alias)
      atype = calias(atype)->get_real_type();

    out << bl() << "case ." << arm.name << "(let value):\n" << bb(false);
    out << bl() << "buffer.storeBytes(of: UInt32(" << i
        << "), toByteOffset: offset, as: UInt32.self)\n";

    switch (atype->id) {
    case FieldType::Struct: {
      auto* s = cflat(atype);
      out << bl() << "NPRPC.marshal_optional_struct(buffer: buffer, offset: offset + 4, value: value) { buf, off in\n"
          << bb(false)
          << bl() << "marshal_" << s->name << "(buffer: buf, offset: off, data: value)\n"
          << eb();
      break;
    }
    case FieldType::String:
      out << bl() << "NPRPC.marshal_optional_struct(buffer: buffer, offset: offset + 4, value: value) { buf, off in\n"
          << bb(false)
          << bl() << "NPRPC.marshal_string(buffer: buf, offset: off, string: value)\n"
          << eb();
      break;
    default: {
      auto [sz, al] = get_type_size_align(atype);
      out << bl() << "let __arm = buffer.size\n"
          << bl() << "buffer.grow(by: " << sz << ")\n"
          << bl() << "buffer.storeBytes(of: UInt32(__arm), toByteOffset: offset + 4, as: UInt32.self)\n";
      break;
    }
    }
    out << eb(false);
  }
  out << eb(); // switch
  out << eb() << "\n"; // function

  // Unmarshal function
  out << "\n// MARK: - Unmarshal " << type_name << "\n";
  out << bl() << "public func unmarshal_" << v->name
      << "(buffer: UnsafeRawPointer, offset: Int) -> " << type_name << " " << bb();
  out << bl() << "let kind = buffer.load(fromByteOffset: offset, as: UInt32.self)\n";
  out << bl() << "let arm_offset = (offset + 4) + Int(buffer.load(fromByteOffset: offset + 4, as: UInt32.self))\n";
  out << bl() << "switch kind " << bb();
  for (size_t i = 0; i < v->arms.size(); ++i) {
    auto& arm = v->arms[i];
    auto* atype = arm.type;
    if (atype->id == FieldType::Alias)
      atype = calias(atype)->get_real_type();

    out << bl() << "case " << i << ":\n" << bb(false);
    out << bl() << "return ." << arm.name << "(";
    switch (atype->id) {
    case FieldType::Struct:
      out << "unmarshal_" << cflat(atype)->name << "(buffer: buffer, offset: arm_offset)";
      break;
    case FieldType::String:
      out << "NPRPC.unmarshal_string(buffer: buffer, offset: arm_offset)";
      break;
    default:
      out << "buffer.load(fromByteOffset: arm_offset, as: UInt8.self) /* TODO: correct type */";
      break;
    }
    out << ")\n";
    out << eb(false);
  }
  out << bl() << "default:\n" << bb(false)
      << bl() << "fatalError(\"Invalid variant discriminant: \\(kind)\")\n"
      << eb(false);
  out << eb(); // switch
  out << eb() << "\n"; // function
}

void SwiftBuilder::emit_protocol(AstInterfaceDecl* ifs)
{
  // Generate Swift protocol for the interface
  emit_line_doc(out, block_depth_.indent(), ifs->doc);
  out << bl() << "public protocol " << swift_type_name(ifs->name) << "Protocol"
      << " " << bb();

  // Emit method signatures
  for (auto& fn : ifs->fns) {
    emit_line_doc(out, block_depth_.indent(),
                  function_doc(fn, ParamDocStyle::Swift, true));
    out << bl() << "func " << swift_method_name(fn->name) << "(";

    // Only emit 'in' parameters
    bool first = true;
    for (auto& arg : fn->args) {
      if (arg->modifier == ArgumentModifier::In) {
        if (!first)
          out << ", ";
        first = false;
        out << arg->name << ": ";
        if (fn->is_stream && arg->type->id == FieldType::Stream) {
          emit_stream_reader_type(fn->stream_decl->stream_in_type(), out);
        } else {
          emit_api_type(arg->type, out, false);
        }
      }
    }

    if (fn->is_stream) {
      if (fn->stream_kind == StreamKind::Bidi) {
        if (!first)
          out << ", ";
        out << "stream: ";
        emit_stream_bidi_type(fn->stream_decl->stream_out_type(),
                              fn->stream_decl->stream_in_type(), out);
      }

      out << ")";
      // raises(...) applies to StreamInit: servant may throw before the stream
      // starts; the client receives a typed Exception reply.
      const char* throws_kw = fn->is_throwing() ? " throws" : "";

      switch (fn->stream_kind) {
      case StreamKind::Server:
        out << throws_kw << " -> AsyncStream<";
        emit_type(fn->stream_decl->stream_out_type(), out);
        out << ">\n";
        break;
      case StreamKind::Client:
      case StreamKind::Bidi:
        out << " async" << throws_kw << "\n";
        break;
      default:
        assert(false);
      }
      continue;
    }

    out << ")";

    // Return type: collect out parameters and return value
    std::vector<AstFunctionArgument*> out_params;
    for (auto& arg : fn->args) {
      if (arg->modifier == ArgumentModifier::Out) {
        out_params.push_back(arg);
      }
    }

    bool has_return = !fn->is_void();
    // Note: IDL async methods are not marked async in protocol - async is a client-side concern
    // Only add throws if the function has raises(...)
    // Except for [coroutine]: the servant itself suspends.
    const std::string throws_kw =
        std::string(fn->is_coroutine ? " async" : "") + (fn->is_throwing() ? " throws" : "");
    if (has_return || !out_params.empty()) {
      out << throws_kw << " -> ";

      // If multiple return values, use tuple
      if ((has_return ? 1 : 0) + out_params.size() > 1) {
        out << "(";
        bool first_ret = true;
        if (has_return) {
          emit_api_type(fn->ret_value, out, false);
          first_ret = false;
        }
        for (auto& out_param : out_params) {
          if (!first_ret) out << ", ";
          first_ret = false;
          emit_api_type(out_param->type, out, false);
        }
        out << ")";
      } else {
        // Single return value
        if (has_return) {
          emit_api_type(fn->ret_value, out, false);
        } else {
          emit_api_type(out_params[0]->type, out, false);
        }
      }
    } else {
      out << throws_kw;
    }

    out << "\n";
  }

  out << eb() << "\n";
}

void SwiftBuilder::emit_client_proxy(AstInterfaceDecl* ifs)
{
  const std::string class_name = swift_type_name(ifs->name);
  const std::string class_id = std::string(ctx_->current_file()) + '/' + ctx_->nm_cur()->full_idl_namespace() + '.' + ifs->name + '#' + SchemaHasher::hash(ifs);

  // The client proxy cannot conform to the protocol because:
  // - Non-IDL-async methods are `async throws` in the proxy but `throws` in the protocol
  //   (Swift: an async method cannot satisfy a sync protocol requirement)
  // - IDL-async and streaming methods also differ
  // The protocol is intended for servant implementations (which stay sync).
  bool can_conform = false;

  out << bl() << "// Client proxy for " << class_name << "\n";
  out << bl() << "// Pure Swift implementation with direct marshalling\n";
  emit_line_doc(out, block_depth_.indent(), ifs->doc);
  if (can_conform) {
    out << bl() << "final public class " << class_name << ": NPRPCObject, " << class_name << "Protocol, @unchecked Sendable " << bb();
  } else {
    out << bl() << "final public class " << class_name << ": NPRPCObject, @unchecked Sendable " << bb();
  }

  // Static getClass to return the class ID
  out << bl() << "public override class var classId: String {\n" << bb(false);
  out << bl() << "\"" << class_id << "\"\n";
  out << eb() << "\n";

  // Constructor (required, so no override keyword)
  out << bl() << "public required init(handle: UnsafeMutableRawPointer) " << bb();
  out << bl() << "super.init(handle: handle)\n";
  out << eb() << "\n";

  // Required Codable initializer (inherited from NPRPCObject)
  out << bl() << "public required init(from decoder: Decoder) throws " << bb();
  out << bl() << "try super.init(from: decoder)\n";
  out << eb() << "\n";

  // Implement protocol methods with marshalling
  for (auto& fn : ifs->fns) {
    // Handle streaming methods separately
    if (fn->is_stream) {
      emit_client_stream_method(ifs, fn);
      continue;
    }

    emit_line_doc(out, block_depth_.indent(),
                  function_doc(fn, ParamDocStyle::Swift, true));
    out << bl() << "public func " << swift_method_name(fn->name) << "(";

    // Emit only 'in' parameters (to match protocol)
    bool first = true;
    for (auto arg : fn->args) {
      if (arg->modifier == ArgumentModifier::In) {
        if (!first) out << ", ";
        first = false;
        out << arg->name << ": ";
        emit_api_type(arg->type, out, true);
      }
    }

    // Client proxy method signatures:
    // - Unreliable (fire-and-forget): `func foo() async`
    // - Reliable: `func foo() async throws` (non-blocking, cooperative-thread-safe)
    if (!fn->is_reliable) {
      out << ") async";
    } else {
      out << ") async throws";
    }

    // Return type - match protocol (out params become return values)
    std::vector<AstFunctionArgument*> out_params;
    for (auto arg : fn->args) {
      if (arg->modifier == ArgumentModifier::Out) {
        out_params.push_back(arg);
      }
    }

    bool has_return = !fn->is_void();
    if (has_return || !out_params.empty()) {
      out << " -> ";

      if ((has_return ? 1 : 0) + out_params.size() > 1) {
        out << "(";
        bool first_ret = true;
        if (has_return) {
          emit_api_type(fn->ret_value, out, false);
          first_ret = false;
        }
        for (auto& out_param : out_params) {
          if (!first_ret) out << ", ";
          first_ret = false;
          emit_api_type(out_param->type, out, false);
        }
        out << ")";
      } else {
        if (has_return) {
          emit_api_type(fn->ret_value, out, false);
        } else {
          emit_api_type(out_params[0]->type, out, false);
        }
      }
    }

    out << " " << bb();

    // For unreliable (fire-and-forget), errors are ignored (no throw)
    const bool can_throw = fn->is_reliable;
    const char* error_stmt = can_throw ? "throw" : "return";

    // Calculate buffer size
    const auto fixed_size = get_arguments_offset() + (fn->in_s ? fn->in_s->size : 0);
    const auto capacity = fixed_size + (fn->in_s ? (fn->in_s->flat ? 0 : 128) : 0);

    if (fn->uses_fd) {
      // Refused up front, like the C++ proxy: only a transport that can carry
      // descriptors may send this call.
      if (can_throw)
        out << bl() << "try requireFdPassing()\n";
      else
        out << bl() << "guard (try? requireFdPassing()) != nil else { return }\n";
    }

    out << bl() << "// Prepare buffer\n";
    out << bl() << "let buffer = FlatBuffer()\n";
    out << bl() << "buffer.prepare(" << capacity << ")\n";
    out << bl() << "buffer.commit(" << fixed_size << ")\n";
    // Use bufData (not `data`) so IDL args named `data` are not shadowed.
    out << bl() << "guard let bufData = buffer.data else { " << error_stmt << " ";
    if (can_throw) {
      out << "BufferError(message: \"Failed to get buffer data\")";
    }
    out << " }\n\n";

    // Write message header
    out << bl() << "// Write message header\n";
    out << bl() << "bufData.storeBytes(of: UInt32(0), toByteOffset: 0, as: UInt32.self)  // size (set later)\n";
    out << bl() << "bufData.storeBytes(of: UInt32(0), toByteOffset: 4, as: UInt32.self)  // msg_id: FunctionCall (MessageId enum value 0)\n";
    out << bl() << "bufData.storeBytes(of: UInt32(0), toByteOffset: 8, as: UInt32.self)  // msg_type: Request\n";
    out << bl() << "bufData.storeBytes(of: UInt32(0), toByteOffset: 12, as: UInt32.self) // reserved\n\n";

    // Write call header
    out << bl() << "// Write call header\n";
    out << bl() << "bufData.storeBytes(of: poaIdx, toByteOffset: " << size_of_header << ", as: UInt16.self)\n";
    out << bl() << "bufData.storeBytes(of: UInt8(0), toByteOffset: " << (size_of_header + 2) << ", as: UInt8.self)  // interface_idx\n";
    out << bl() << "bufData.storeBytes(of: UInt8(" << fn->idx << "), toByteOffset: " << (size_of_header + 3) << ", as: UInt8.self)  // function_idx\n";
    out << bl() << "bufData.storeBytes(of: objectId, toByteOffset: " << (size_of_header + 8) << ", as: UInt64.self)\n\n";

    // Marshal input arguments
    if (fn->in_s) {
      out << bl() << "// Marshal input arguments\n";

      // Always create struct instance
      out << bl() << "var inArgs = " << ns(fn->in_s->nm) << fn->in_s->name << "()\n";

      int ix = 0;
      for (auto arg : fn->args) {
        if (arg->modifier == ArgumentModifier::Out) continue;
        ++ix;
        if (arg->type->id == FieldType::Fd) {
          // The message gets a duplicate; the caller's descriptor stays open.
          if (can_throw)
            out << bl() << "inArgs._" << ix << " = try buffer.attachFD(duplicating: " << arg->name << ")\n";
          else
            out << bl() << "inArgs._" << ix << " = (try? buffer.attachFD(duplicating: " << arg->name << ")) ?? UInt32.max\n";
        } else {
          out << bl() << "inArgs._" << ix << " = " << arg->name << "\n";
        }
      }

      out << bl() << ns(fn->in_s->nm) << "marshal_" << fn->in_s->name << "(buffer: buffer, offset: " << get_arguments_offset() << ", data: inArgs)\n\n";
    }

    // Set message size (must be done after marshalling as optionals/vectors may extend buffer)
    out << bl() << "guard let finalData = buffer.data else { " << error_stmt << " ";
    if (can_throw) {
      out << "BufferError(message: \"Failed to get buffer data\")";
    }
    out << " }\n";
    out << bl() << "finalData.storeBytes(of: UInt32(buffer.size), toByteOffset: 0, as: UInt32.self)\n\n";

    // Send Request
    if (!fn->is_reliable) {
      // Unreliable: write and return. Must not use sendAsync — that enqueues
      // a reply waiter the server never satisfies (see NPRPCObject.sendUnreliable).
      out << bl() << "// Send unreliable (no reply expected)\n";
      out << bl() << "sendUnreliable(buffer: buffer)\n";
    } else {
      // Reliable: use async/await so callers don't block Swift's cooperative pool.
      out << bl() << "// Send and receive\n";
      out << bl() << "try Task.checkCancellation()\n";
      out << bl() << "let responseBuffer = try await sendAsyncReceive(buffer: buffer, timeout: timeout)\n\n";

      // Handle reply
      out << bl() << "// Handle reply\n";
      out << bl() << "let stdReply = try handleStandardReply(buffer: responseBuffer)\n";
      if (fn->ex) {
        out << bl() << "if stdReply == 1 { throw " << ctx_->current_file() << "_throwException(buffer: responseBuffer) }\n";
      }

      if (!fn->out_s) {
        out << bl() << "if stdReply != 0 { throw UnexpectedReplyError(message: \"Unexpected reply\") }\n";
      } else {
        out << bl() << "if stdReply != -1 { throw UnexpectedReplyError(message: \"Unexpected reply\") }\n\n";

        // Unmarshal output arguments
        out << bl() << "guard let responseData = responseBuffer.data else { throw BufferError(message: \"Failed to get response data\") }\n";
        out << bl() << "guard check_" << make_safety_check_name(fn->out_s)
            << "(buffer: responseData, bufferSize: responseBuffer.size, offset: " << size_of_header
            << ") else { throw BufferError(message: \"Invalid RPC response (malformed data or incompatible IDL contract)\") }\n";

        bool out_needs_endpoint = false;
        for (auto f : fn->out_s->fields) {
          if (contains_object(f->type)) {
            out_needs_endpoint = true;
            break;
          }
        }

        if (out_needs_endpoint) {
          out << bl() << "let out = try " << ns(fn->out_s->nm) << "unmarshal_" << fn->out_s->name << "(buffer: responseData, offset: " << size_of_header << ", endpoint: endpoint)\n";
        } else {
          out << bl() << "let out = " << ns(fn->out_s->nm) << "unmarshal_" << fn->out_s->name << "(buffer: responseData, offset: " << size_of_header << ")\n";
        }

        // Descriptors travel beside the reply; the fields hold their indices.
        auto out_value = [&](int ix) {
          if (fn->out_s->fields[ix - 1]->type->id == FieldType::Fd)
            return "__fd_" + std::to_string(ix);
          return "out._" + std::to_string(ix);
        };
        for (size_t i = 0; i < fn->out_s->fields.size(); ++i) {
          if (fn->out_s->fields[i]->type->id != FieldType::Fd)
            continue;
          out << bl() << "guard let __fd_" << i + 1 << " = responseBuffer.takeFD(out._" << i + 1
              << ") else { throw ExceptionBadInput() }\n";
        }

        // Return output values
        if ((has_return ? 1 : 0) + out_params.size() > 1) {
          // Multiple return values - use tuple
          out << bl() << "return (";
          bool first_ret = true;
          int ix = 0;
          if (has_return) {
            out << out_value(1);
            first_ret = false;
            ix = 1;
          }
          for (auto out_arg : fn->args) {
            if (out_arg->modifier == ArgumentModifier::In) continue;
            ++ix;
            if (!first_ret) out << ", ";
            first_ret = false;
            out << out_value(ix);
          }
          out << ")\n";
        } else {
          // Single return value or out parameter
          out << bl() << "return " << out_value(1) << "\n";
        }
      }
    }

    out << eb() << "\n";
  }

  out << eb() << "\n";
}

void SwiftBuilder::emit_client_stream_method(AstInterfaceDecl* ifs, AstFunctionDecl* fn)
{
  auto* stream_decl = fn->stream_decl;
  assert(stream_decl != nullptr);

  emit_line_doc(out, block_depth_.indent(),
                function_doc(fn, ParamDocStyle::Swift, true));
  out << bl() << "public func " << swift_method_name(fn->name) << "(";

  // Emit only 'in' parameters
  bool first = true;
  for (auto arg : fn->args) {
    if (arg->modifier == ArgumentModifier::In && arg != fn->stream_arg) {
      if (!first) out << ", ";
      first = false;
      out << arg->name << ": ";
      emit_type(arg->type, out);
    }
  }

  out << ") throws -> ";
  emit_stream_proxy_return_type(fn, out);
  out << " " << bb();

  // Generate unique stream ID
  out << bl() << "let streamId = "
      << (fn->stream_kind == StreamKind::Server && !fn->is_reliable
            ? "nprpc_generate_unreliable_stream_id()" : "nprpc_generate_stream_id()")
      << "\n\n";

  // Calculate buffer sizes for StreamInit
  const auto args_offset = get_stream_init_arguments_offset();
  const auto fixed_size = args_offset + (fn->in_s ? fn->in_s->size : 0);
  const auto capacity = fixed_size + (fn->in_s ? (fn->in_s->flat ? 0 : 128) : 0);

  out << bl() << "// Prepare StreamInit buffer\n";
  out << bl() << "let buffer = FlatBuffer()\n";
  out << bl() << "buffer.prepare(" << capacity << ")\n";
  out << bl() << "buffer.commit(" << fixed_size << ")\n";
  out << bl() << "guard let data = buffer.data else { throw BufferError(message: \"Failed to get buffer data\") }\n\n";

  // Write message header with StreamInitialization message ID
  out << bl() << "// Write StreamInit message header\n";
  out << bl() << "data.storeBytes(of: UInt32(0), toByteOffset: 0, as: UInt32.self)  // size (set later)\n";
  out << bl() << "data.storeBytes(of: impl.MessageId.StreamInitialization.rawValue, toByteOffset: 4, as: UInt32.self)\n";
  out << bl() << "data.storeBytes(of: impl.MessageType.Request.rawValue, toByteOffset: 8, as: UInt32.self)\n";
  out << bl() << "data.storeBytes(of: UInt32(0), toByteOffset: 12, as: UInt32.self)  // reserved\n\n";

  // Write StreamInit fields (matching C++ struct layout with alignment)
  out << bl() << "// Write StreamInit fields\n";
  out << bl() << "data.storeBytes(of: streamId, toByteOffset: " << size_of_header << ", as: UInt64.self)  // offset 0\n";
  out << bl() << "data.storeBytes(of: poaIdx, toByteOffset: " << (size_of_header + 8) << ", as: UInt16.self)  // offset 8\n";
  out << bl() << "data.storeBytes(of: UInt8(0), toByteOffset: " << (size_of_header + 10) << ", as: UInt8.self)  // interface_idx at offset 10\n";
  out << bl() << "data.storeBytes(of: objectId, toByteOffset: " << (size_of_header + 16) << ", as: UInt64.self)  // offset 16 (after 5-byte pad)\n";
  out << bl() << "data.storeBytes(of: UInt8(" << fn->idx << "), toByteOffset: " << (size_of_header + 24) << ", as: UInt8.self)  // func_idx at offset 24\n";
  out << bl() << "data.storeBytes(of: impl.StreamKind.";
  switch (fn->stream_kind) {
  case StreamKind::Server:
    out << "Server";
    break;
  case StreamKind::Client:
    out << "Client";
    break;
  case StreamKind::Bidi:
    out << "Bidi";
    break;
  default:
    assert(false);
  }
  out << ".rawValue, toByteOffset: " << (size_of_header + 25) << ", as: UInt8.self)\n";
  // initial_credits at offset 28: advertise the reader window when this side
  // consumes (server/bidi downloads); 0 for upload-only streams.
  out << bl() << "data.storeBytes(of: ";
  if (fn->stream_kind == StreamKind::Client) {
    out << "UInt32(0)";
  } else {
    out << "defaultReaderWindow";
  }
  out << ", toByteOffset: " << (size_of_header + 28)
      << ", as: UInt32.self)  // initial_credits at offset 28\n\n";

  // Marshal input arguments if any
  if (fn->in_s) {
    out << bl() << "// Marshal input arguments\n";
    out << bl() << "var inArgs = " << ns(fn->in_s->nm) << fn->in_s->name << "()\n";

    int ix = 0;
    for (auto arg : fn->args) {
      if (arg->modifier == ArgumentModifier::Out || arg == fn->stream_arg) continue;
      ++ix;
      out << bl() << "inArgs._" << ix << " = " << arg->name << "\n";
    }

    out << bl() << ns(fn->in_s->nm) << "marshal_" << fn->in_s->name << "(buffer: buffer, offset: " << args_offset << ", data: inArgs)\n\n";
  }

  // Set message size
  out << bl() << "guard let finalData = buffer.data else { throw BufferError(message: \"Failed to get buffer data\") }\n";
  out << bl() << "finalData.storeBytes(of: UInt32(buffer.size), toByteOffset: 0, as: UInt32.self)\n\n";

  out << bl() << "guard let session = nprpc_object_get_session(self.handle),\n";
  out << bl() << "      let streamManager = nprpc_session_get_stream_manager(session) else {\n";
  out << bl() << "  throw RuntimeError(message: \"Failed to get session for stream\")\n";
  out << bl() << "}\n\n";

  switch (fn->stream_kind) {
  case StreamKind::Server:
    // producerWindow matches the initial_credits advertised above.
    out << bl() << "let reader = NPRPC.createStreamManagerReader(streamManager: streamManager, streamId: streamId, buffer: buffer, unreliable: " << (fn->is_reliable ? "false" : "true") << ", producerWindow: defaultReaderWindow, deserializer: ";
    emit_stream_deserializer(stream_decl->stream_out_type(), "self.endpoint",
                             out);
    out << ")\n";
    break;
  case StreamKind::Client:
    out << bl() << "let writer = NPRPC.createStreamManagerWriter(streamManager: streamManager, streamId: streamId, initialPayloadCapacity: "
        << estimate_stream_initial_payload_capacity(stream_decl->stream_in_type())
        << ", serializer: ";
    emit_stream_serializer(stream_decl->stream_in_type(), out);
    out << ")\n";
    break;
  case StreamKind::Bidi:
    out << bl() << "let stream = NPRPC.createStreamManagerBidiStream(streamManager: streamManager, streamId: streamId, buffer: buffer, initialPayloadCapacity: "
        << estimate_stream_initial_payload_capacity(stream_decl->stream_in_type())
      << ", unreliable: " << (fn->is_reliable ? "false" : "true")
        << ", producerWindow: defaultReaderWindow"
        << ", serializer: ";
    emit_stream_serializer(stream_decl->stream_in_type(), out);
    out << ", deserializer: ";
    emit_stream_deserializer(stream_decl->stream_out_type(), "self.endpoint",
                             out);
    out << ")\n";
    break;
  default:
    assert(false);
  }

  // A reader registered above would otherwise stay registered until the session closes.
  const char* const on_failure = fn->stream_kind == StreamKind::Server ? "reader.abandon()"
                               : fn->stream_kind == StreamKind::Bidi   ? "stream.reader.abandon()"
                                                                       : "";
  out << bl() << "let hasException = try NPRPC.openStream(session: session, buffer: buffer, timeout: self.timeout, onFailure: { "
      << on_failure << " })\n";
  // The reply body remains in `buffer` (send_receive overwrote it).
  if (fn->is_throwing()) {
    out << bl() << "if hasException { throw " << ctx_->current_file()
        << "_throwException(buffer: buffer) }\n";
  } else {
    out << bl() << "if hasException { throw RuntimeError(message: \"The server raised an exception this method doesn't declare\") }\n";
  }

  switch (fn->stream_kind) {
  case StreamKind::Server:
    out << bl() << "return reader\n";
    break;
  case StreamKind::Client:
    out << bl() << "return writer\n";
    break;
  case StreamKind::Bidi:
    out << bl() << "return stream\n";
    break;
  default:
    assert(false);
  }

  out << eb() << "\n";
}

void SwiftBuilder::emit_servant_base(AstInterfaceDecl* ifs)
{
  const std::string class_name = swift_type_name(ifs->name);
  const std::string servant_name = class_name + "Servant";

  out << bl() << "// Servant base for " << class_name << "\n";
  emit_line_doc(out, block_depth_.indent(), ifs->doc);
  out << bl() << "open class " << servant_name << ": NPRPCServant, " << class_name << "Protocol, @unchecked Sendable " << bb();

  // Constructor
  out << bl() << "public override init() { super.init() }\n\n";

  // getClass() override - return the fully qualified interface class name
  const std::string class_id = std::string(ctx_->current_file()) + '/' + ctx_->nm_cur()->full_idl_namespace() + '.' + ifs->name + '#' + SchemaHasher::hash(ifs);
  out << bl() << "public override func getClass() -> String " << bb();
  out << bl() << "return \"" << class_id << "\"\n";
  out << eb() << "\n";

  // Protocol method stubs (abstract methods to be implemented by subclass)
  for (auto& fn : ifs->fns) {
    emit_line_doc(out, block_depth_.indent(),
                  function_doc(fn, ParamDocStyle::Swift, true));
    out << bl() << "open func " << swift_method_name(fn->name) << "(";

    // Emit only 'in' parameters (to match protocol)
    bool first = true;
    for (auto arg : fn->args) {
      if (arg->modifier == ArgumentModifier::In) {
        if (!first) out << ", ";
        first = false;
        out << arg->name << ": ";
        if (fn->is_stream && arg->type->id == FieldType::Stream) {
          emit_stream_reader_type(fn->stream_decl->stream_in_type(), out);
        } else {
          emit_api_type(arg->type, out, false);
        }
      }
    }

    if (fn->is_stream) {
      if (fn->stream_kind == StreamKind::Bidi) {
        if (!first) out << ", ";
        out << "stream: ";
        emit_stream_bidi_type(fn->stream_decl->stream_out_type(),
                              fn->stream_decl->stream_in_type(), out);
      }

      out << ")";
      const char* throws_kw = fn->is_throwing() ? " throws" : "";
      switch (fn->stream_kind) {
      case StreamKind::Server:
        out << throws_kw << " -> AsyncStream<";
        emit_type(fn->stream_decl->stream_out_type(), out);
        out << "> " << bb();
        break;
      case StreamKind::Client:
      case StreamKind::Bidi:
        out << " async" << throws_kw << " " << bb();
        break;
      default:
        assert(false);
      }
      out << bl() << "fatalError(\"Subclass must implement " << swift_method_name(fn->name) << "\")\n";
      out << eb() << "\n";
      continue;
    }

    // Servant methods only have throws if they have raises(...) in IDL
    out << ")" << (fn->is_coroutine ? " async" : "") << (fn->is_throwing() ? " throws" : "");

    // Return type - match protocol
    std::vector<AstFunctionArgument*> out_params;
    for (auto arg : fn->args) {
      if (arg->modifier == ArgumentModifier::Out) {
        out_params.push_back(arg);
      }
    }

    bool has_return = !fn->is_void();
    if (has_return || !out_params.empty()) {
      out << " -> ";

      if ((has_return ? 1 : 0) + out_params.size() > 1) {
        out << "(";
        bool first_ret = true;
        if (has_return) {
          emit_api_type(fn->ret_value, out, false);
          first_ret = false;
        }
        for (auto& out_param : out_params) {
          if (!first_ret) out << ", ";
          first_ret = false;
          emit_api_type(out_param->type, out, false);
        }
        out << ")";
      } else {
        if (has_return) {
          emit_api_type(fn->ret_value, out, false);
        } else {
          emit_api_type(out_params[0]->type, out, false);
        }
      }
    }

    out << " " << bb();
    out << bl() << "fatalError(\"Subclass must implement " << swift_method_name(fn->name) << "\")\n";
    out << eb() << "\n";
  }

  // Dispatch method
  out << bl() << "// Dispatch incoming RPC calls\n";
  out << bl() << "public override func dispatch(buffer: FlatBuffer, remoteEndpoint: NPRPCEndpoint) " << bb();

  out << bl() << "guard let data = buffer.data else { return }\n\n";

  // Check if this interface has any streaming methods
  bool has_streaming = false;
  for (auto& fn : ifs->fns) {
    if (fn->is_stream) {
      has_streaming = true;
      break;
    }
  }

  if (has_streaming) {
    // Need to check message type first
    out << bl() << "// Check message type to route streaming vs regular calls\n";
    out << bl() << "let msgId = data.load(fromByteOffset: MemoryLayout<NPRPC.impl.Header>.offset(of: \\NPRPC.impl.Header.msg_id)!, as: UInt32.self)\n\n";
    out << bl() << "if msgId == impl.MessageId.StreamInitialization.rawValue " << bb();

    // Streaming dispatch path
    out << bl() << "let streamFuncIdx = data.load(fromByteOffset: (" <<
      size_of_header << " + MemoryLayout<NPRPC.impl.StreamInit>.offset(of: \\NPRPC.impl.StreamInit.func_idx)!), as: UInt8.self)\n";
    out << bl() << "switch streamFuncIdx " << bb();

    for (auto& fn : ifs->fns) {
      if (!fn->is_stream) continue;
      out << bl() << "case " << fn->idx << ": // " << fn->name << "\n" << bb(false);
      emit_servant_stream_dispatch(ifs, fn);
      out << eb(false);
    }

    out << bl() << "default:\n";
    out << bl() << "  makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Error_UnknownFunctionIdx)\n";
    out << eb(false) << bl() << "} // switch streamFuncIdx\n";
    out << bl() << "return\n";
    out << eb() << "\n";
  }

  // Regular function call dispatch
  out << bl() << "// Read function index from CallHeader\n";
  out << bl() << "let functionIdx = data.load(fromByteOffset: (" <<
    size_of_header << " + MemoryLayout<NPRPC.impl.CallHeader>.offset(of: \\NPRPC.impl.CallHeader.function_idx)!), as: UInt8.self)\n\n";

  // Switch on function index
  out << bl() << "switch functionIdx " << bb();

  for (auto& fn : ifs->fns) {
    // Skip streaming methods - they're handled above in StreamInit path
    if (fn->is_stream) {
      continue;
    }

    out << bl() << "case " << fn->idx << ": // " << fn->name << "\n" << bb(false);

    // Safety check for untrusted interfaces before unmarshalling
    if (!ifs->trusted && fn->in_s) {
      out << bl() << "// Validate input buffer for untrusted interface\n";
      out << bl() << "guard check_" << make_safety_check_name(fn->in_s) << "(buffer: data, bufferSize: buffer.size, offset: " << get_arguments_offset() << ") else " << bb();
      out << bl() << "makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Error_BadInput)\n";
      out << bl() << "return\n";
      out << eb() << "\n";
    }

    // Unmarshal input arguments
    if (fn->in_s) {
      out << bl() << "// Unmarshal input arguments\n";
      bool in_needs_endpoint = false;
      for (auto f : fn->in_s->fields) {
        if (contains_object(f->type)) {
          in_needs_endpoint = true;
          break;
        }
      }

      if (in_needs_endpoint) {
        // Unmarshalling objects can throw - wrap in do-catch
        out << bl() << "let ia: " << ns(fn->in_s->nm) << fn->in_s->name << "\n";
        out << bl() << "do {\n";
        out << bl() << "  ia = try " << ns(fn->in_s->nm) << "unmarshal_" << fn->in_s->name << "(buffer: data, offset: " << get_arguments_offset() << ", endpoint: remoteEndpoint)\n";
        out << bl() << "} catch {\n";
        out << bl() << "  makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Error_BadInput)\n";
        out << bl() << "  return\n";
        out << bl() << "}\n";
      } else {
        out << bl() << "let ia = " << ns(fn->in_s->nm) << "unmarshal_" << fn->in_s->name << "(buffer: data, offset: " << get_arguments_offset() << ")\n";
      }
    }

    // Descriptors: taken out of the message now, before the reply below
    // reuses the buffer and drops whatever is still attached.
    if (fn->in_s) {
      for (size_t i = 0; i < fn->in_s->fields.size(); ++i) {
        if (fn->in_s->fields[i]->type->id != FieldType::Fd)
          continue;
        out << bl() << "guard let __fd_" << i + 1 << " = buffer.takeFD(ia._" << i + 1 << ") else " << bb();
        out << bl() << "makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Error_BadInput)\n";
        out << bl() << "return\n";
        out << eb() << "\n";
      }
    }

    // A [coroutine] method carries on without this dispatch, with its own reply
    // buffer, which shadows `buffer` below.
    if (fn->is_coroutine) {
      if (fn->in_s)
        out << bl() << "nonisolated(unsafe) let __ia = ia\n";
      out << bl() << "guard let __call = NPRPCDeferredCall.begin() else { return }\n";
      out << bl() << "__call.start { [self] buffer in\n" << bb(false);
    }

    // Prepare output buffer if needed
    if (fn->out_s && !fn->out_s->flat) {
      const auto offset = size_of_header;
      const auto initial_size = offset + fn->out_s->size;
      out << bl() << "// Prepare output buffer\n";
      out << bl() << "let obuf = buffer\n";
      out << bl() << "obuf.consume(obuf.size)\n";
      out << bl() << "obuf.prepare(" << (initial_size + 128) << ")\n";
      out << bl() << "obuf.commit(" << initial_size << ")\n";
    }

    // Call the implementation
    out << bl() << "\n";
    if (fn->ex) {
      out << bl() << "do {\n" << bb(false);
    }

    // Call user's implementation - returns value(s)
    std::vector<AstFunctionArgument*> out_params;
    for (auto arg : fn->args) {
      if (arg->modifier == ArgumentModifier::Out) {
        out_params.push_back(arg);
      }
    }
    bool has_return = !fn->is_void();
    const std::string try_prefix = std::string(fn->is_throwing() ? "try " : "") +
                                   (fn->is_coroutine ? "await " : "");

    if ((has_return ? 1 : 0) + out_params.size() > 1) {
      // Tuple destructuring
      out << bl() << "let (";
      bool first_ret = true;
      if (has_return) {
        out << "__ret_val";
        first_ret = false;
      }
      for (auto out_arg : out_params) {
        if (!first_ret) out << ", ";
        first_ret = false;
        out << "_out_" << out_arg->name;
      }
      out << ") = " << try_prefix << swift_method_name(fn->name) << "(";
    } else if (has_return || !out_params.empty()) {
      // Single return value
      out << bl() << "let ";
      if (has_return) {
        out << "__ret_val";
      } else {
        out << "_out_" << out_params[0]->name;
      }
      out << " = " << try_prefix << swift_method_name(fn->name) << "(";
    } else {
      // No return
      out << bl() << try_prefix << swift_method_name(fn->name) << "(";
    }

    size_t in_ix = 0, idx = 0;
    for (auto arg : fn->args) {
      if (arg->modifier == ArgumentModifier::In) {
        if (idx > 0) out << ", ";
        ++in_ix;
        out << arg->name << ": "
            << (arg->type->id == FieldType::Fd ? "__fd_" : fn->is_coroutine ? "__ia._" : "ia._") << in_ix;
        ++idx;
      }
    }
    out << ")\n";

    // Marshal output
    if (!fn->out_s) {
      // [unreliable] fire-and-forget: client never waits — leave buffer empty.
      if (fn->is_reliable) {
        out << bl() << "// Send success\n";
        out << bl() << "makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Success)\n";
      }
    } else {
      if (fn->out_s->flat) {
        const auto offset = size_of_header;
        const auto initial_size = offset + fn->out_s->size;
        out << bl() << "// Prepare output buffer\n";
        out << bl() << "let obuf = buffer\n";
        out << bl() << "obuf.consume(obuf.size)\n";
        out << bl() << "obuf.prepare(" << initial_size << ")\n";
        out << bl() << "obuf.commit(" << initial_size << ")\n";
      }

      out << bl() << "// Marshal output arguments\n";
      out << bl() << "var out_data = " << fn->out_s->name << "()\n";

      int ix = 0;
      // An fd output is attached to the reply; its field holds the index.
      auto out_value = [](AstTypeDecl* type, const std::string& name) {
        return type->id == FieldType::Fd ? "buffer.attachFD(" + name + ")" : name;
      };
      if (!fn->is_void()) {
        out << bl() << "out_data._1 = " << out_value(fn->ret_value, "__ret_val") << "\n";
        ix = 1;
      }
      for (auto out_arg : out_params) {
        ++ix;
        out << bl() << "out_data._" << ix << " = " << out_value(out_arg->type, "_out_" + out_arg->name) << "\n";
      }
      out << "\n";

      out << bl() << ns(fn->out_s->nm) << "marshal_" << fn->out_s->name << "(buffer: buffer, offset: " << size_of_header << ", data: out_data)\n";
      out << bl() << "guard let outData = buffer.data else { return }\n";
      out << bl() << "outData.storeBytes(of: UInt32(buffer.size), toByteOffset: 0, as: UInt32.self)\n";
      out << bl() << "outData.storeBytes(of: impl.MessageId.BlockResponse.rawValue, toByteOffset: 4, as: UInt32.self)\n";
      out << bl() << "outData.storeBytes(of: impl.MessageType.Answer.rawValue, toByteOffset: 8, as: UInt32.self)\n";
    }

    // Handle exception
    if (fn->is_throwing()) {
      auto declared_exceptions = fn->exceptions;
      if (declared_exceptions.empty() && fn->ex)
        declared_exceptions.push_back(fn->ex);

      const auto offset = size_of_header;
      out << eb();
      for (auto* ex : declared_exceptions) {
        const auto initial_size = offset + ex->size;
        out << bl() << "catch let e as " << ex->name << " {\n" << bb(false);
        out << bl() << "let obuf = buffer\n";
        out << bl() << "obuf.consume(obuf.size)\n";
        out << bl() << "obuf.prepare(" << initial_size << ")\n";
        out << bl() << "obuf.commit(" << initial_size << ")\n";
        out << bl() << "guard let exData = obuf.data else { return }\n";
        out << bl() << "marshal_" << ex->name << "(buffer: obuf, offset: " << offset << ", data: e)\n";
        out << bl() << "exData.storeBytes(of: UInt32(obuf.size), toByteOffset: 0, as: UInt32.self)\n";
        out << bl() << "exData.storeBytes(of: impl.MessageId.Exception.rawValue, toByteOffset: 4, as: UInt32.self)\n";
        out << bl() << "exData.storeBytes(of: impl.MessageType.Answer.rawValue, toByteOffset: 8, as: UInt32.self)\n";
        out << eb();
      }
      out << bl() << "catch {\n" << bb(false);
      out << bl() << "makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Error_Unknown)\n";
      out << eb();
    }

    if (fn->is_coroutine)
      out << eb();

    out << eb(false);
  }

  // Default case
  out << bl() << "default:\n";
  out << bl() << "  makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Error_UnknownFunctionIdx)\n";

  out << eb(false) << bl() << "} // switch\n";
  out << eb(false) << bl() << "} // dispatch\n";
  out << eb() << "\n";
}

void SwiftBuilder::emit_servant_stream_dispatch(AstInterfaceDecl* ifs,
                                                AstFunctionDecl* fn)
{
  auto* stream_decl = fn->stream_decl;
  assert(stream_decl != nullptr);

  // Streaming dispatch:
  // 1. Read stream_id / args from StreamInit
  // 2. Build reader/writer wrappers
  // 3. Invoke servant (raises → typed Exception reply on init failure)
  // 4. Pump / Task for ongoing stream work

  out << bl() << "// Streaming method dispatch\n";
  out << bl() << "guard let data = buffer.data else { return }\n";
  out << bl() << "let streamId = data.load(fromByteOffset: (" <<
    size_of_header << " + MemoryLayout<NPRPC.impl.StreamInit>.offset(of: \\NPRPC.impl.StreamInit.stream_id)!), as: UInt64.self)\n\n";

  constexpr auto args_offset = get_stream_init_arguments_offset();
  if (fn->in_s) {
    if (!ifs->trusted) {
      out << bl() << "// Validate input buffer for untrusted interface\n";
      out << bl() << "guard check_"
          << make_safety_check_name(fn->in_s)
          << "(buffer: data, bufferSize: buffer.size, offset: " << args_offset
          << ") else " << bb();
      out << bl() << "makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Error_BadInput)\n";
      out << bl() << "return\n";
      out << eb() << "\n";
    }

    out << bl() << "// Unmarshal input arguments\n";
    bool in_needs_endpoint = false;
    for (auto f : fn->in_s->fields) {
      if (contains_object(f->type)) {
        in_needs_endpoint = true;
        break;
      }
    }

    if (in_needs_endpoint) {
      out << bl() << "let ia: " << ns(fn->in_s->nm) << fn->in_s->name << "\n";
      out << bl() << "do {\n";
      out << bl() << "  ia = try " << ns(fn->in_s->nm) << "unmarshal_"
          << fn->in_s->name << "(buffer: data, offset: " << args_offset
          << ", endpoint: remoteEndpoint)\n";
      out << bl() << "} catch {\n";
      out << bl() << "  makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Error_BadInput)\n";
      out << bl() << "  return\n";
      out << bl() << "}\n\n";
    } else {
      out << bl() << "let ia = " << ns(fn->in_s->nm) << "unmarshal_"
          << fn->in_s->name << "(buffer: data, offset: " << args_offset
          << ")\n\n";
    }
  }

  out << bl() << "guard let sessionCtx = self.sessionContext,\n";
  out << bl() << "      let streamManager = nprpc_get_stream_manager(sessionCtx) else {\n";
  out << bl() << "  makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Error_BadInput)\n";
  out << bl() << "  return\n";
  out << bl() << "}\n";

  // Build argument list for the servant call (shared).
  auto emit_call_args = [&](std::ostream& os, const char* reader_name) {
    bool first = true;
    int ix = 0;
    for (auto arg : fn->args) {
      if (arg->modifier == ArgumentModifier::Out)
        continue;
      if (!first)
        os << ", ";
      first = false;
      if (arg->type->id == FieldType::Stream) {
        os << arg->name << ": " << reader_name;
        continue;
      }
      ++ix;
      os << arg->name << ": ia._" << ix;
    }
    if (fn->stream_kind == StreamKind::Bidi) {
      if (!first)
        os << ", ";
      os << "stream: stream";
    }
  };

  // Exception catch blocks for StreamInit (mirrors regular RPC dispatch).
  auto emit_stream_init_exception_catches = [&]() {
    if (!fn->is_throwing())
      return;
    auto declared_exceptions = fn->exceptions;
    if (declared_exceptions.empty() && fn->ex)
      declared_exceptions.push_back(fn->ex);
    const auto offset = size_of_header;
    for (auto* ex : declared_exceptions) {
      const auto initial_size = offset + ex->size;
      out << bl() << "catch let e as " << ex->name << " {\n" << bb(false);
      out << bl() << "let obuf = buffer\n";
      out << bl() << "obuf.consume(obuf.size)\n";
      out << bl() << "obuf.prepare(" << initial_size << ")\n";
      out << bl() << "obuf.commit(" << initial_size << ")\n";
      out << bl() << "guard let exData = obuf.data else { return }\n";
      out << bl() << "marshal_" << ex->name << "(buffer: obuf, offset: "
          << offset << ", data: e)\n";
      out << bl() << "exData.storeBytes(of: UInt32(obuf.size), toByteOffset: 0, as: UInt32.self)\n";
      out << bl() << "exData.storeBytes(of: impl.MessageId.Exception.rawValue, toByteOffset: 4, as: UInt32.self)\n";
      out << bl() << "exData.storeBytes(of: impl.MessageType.Answer.rawValue, toByteOffset: 8, as: UInt32.self)\n";
      out << eb();
    }
    out << bl() << "catch {\n" << bb(false);
    out << bl() << "makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Error_Unknown)\n";
    out << eb();
  };

  switch (fn->stream_kind) {
  case StreamKind::Server: {
    out << bl() << "let initialCredits = data.load(fromByteOffset: "
        << (size_of_header + 28) << ", as: UInt32.self)\n";
    out << bl() << "let writer = NPRPC.createStreamManagerWriter(streamManager: streamManager, streamId: streamId, initialPayloadCapacity: "
        << estimate_stream_initial_payload_capacity(stream_decl->stream_out_type())
        << ", initialCredits: initialCredits, serializer: ";
    emit_stream_serializer(stream_decl->stream_out_type(), out);
    out << ")\n";

    // Server streams return AsyncStream synchronously — try/catch covers raises.
    if (fn->is_throwing())
      out << bl() << "do {\n" << bb(false);

    out << bl() << "let source = "
        << (fn->is_throwing() ? "try " : "")
        << swift_method_name(fn->name) << "(";
    emit_call_args(out, "reader");
    out << ")\n";
    out << bl() << "nprpc_stream_manager_defer_stream_start(streamManager, streamId)\n";
    out << bl() << "makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Success)\n";
    out << bl() << "Task {\n" << bb(false);
    out << bl() << "for await value in source {\n" << bb(false);
    out << bl() << "try await writer.write(value)\n";
    out << eb();
    out << bl() << "writer.close()\n";
    out << eb() << "\n";

    if (fn->is_throwing()) {
      out << eb(); // do
      emit_stream_init_exception_catches();
    }
    break;
  }
  case StreamKind::Client: {
    out << bl() << "let reader = NPRPC.createStreamManagerReader(streamManager: streamManager, streamId: streamId, buffer: buffer, unreliable: "
        << (fn->is_reliable ? "false" : "true") << ", deserializer: ";
    emit_stream_deserializer(stream_decl->stream_in_type(), "remoteEndpoint",
                             out);
    out << ")\n";

    if (fn->is_throwing()) {
      // Probe init-time throws (before first stream read) so they become
      // the StreamInit Exception reply, matching C++ Task::done() rethrow.
      out << bl() << "switch nprpcProbeStreamInit(\n";
      out << bl() << "  body: { [self] in\n";
      out << bl() << "    try await self." << swift_method_name(fn->name) << "(";
      emit_call_args(out, "reader");
      out << ")\n";
      out << bl() << "  },\n";
      out << bl() << "  installFirstAccess: { reader.onFirstAccess = $0 }\n";
      out << bl() << ") {\n";
      out << bl() << "case .started:\n";
      out << bl() << "  makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Success)\n";
      out << bl() << "case .initError(let error):\n";
      out << bl() << "  do {\n";
      out << bl() << "    throw error\n";
      // Exception catches are indented one level for the case body
      {
        auto declared_exceptions = fn->exceptions;
        if (declared_exceptions.empty() && fn->ex)
          declared_exceptions.push_back(fn->ex);
        const auto offset = size_of_header;
        for (auto* ex : declared_exceptions) {
          const auto initial_size = offset + ex->size;
          out << bl() << "  } catch let e as " << ex->name << " {\n";
          out << bl() << "    let obuf = buffer\n";
          out << bl() << "    obuf.consume(obuf.size)\n";
          out << bl() << "    obuf.prepare(" << initial_size << ")\n";
          out << bl() << "    obuf.commit(" << initial_size << ")\n";
          out << bl() << "    guard let exData = obuf.data else { return }\n";
          out << bl() << "    marshal_" << ex->name
              << "(buffer: obuf, offset: " << offset << ", data: e)\n";
          out << bl() << "    exData.storeBytes(of: UInt32(obuf.size), toByteOffset: 0, as: UInt32.self)\n";
          out << bl() << "    exData.storeBytes(of: impl.MessageId.Exception.rawValue, toByteOffset: 4, as: UInt32.self)\n";
          out << bl() << "    exData.storeBytes(of: impl.MessageType.Answer.rawValue, toByteOffset: 8, as: UInt32.self)\n";
        }
        out << bl() << "  } catch {\n";
        out << bl() << "    makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Error_Unknown)\n";
        out << bl() << "  }\n";
      }
      out << bl() << "}\n";
    } else {
      out << bl() << "makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Success)\n";
      out << bl() << "Task {\n" << bb(false);
      out << bl() << "await " << swift_method_name(fn->name) << "(";
      emit_call_args(out, "reader");
      out << ")\n";
      out << eb() << "\n";
    }
    break;
  }
  case StreamKind::Bidi: {
    out << bl() << "let initialCredits = data.load(fromByteOffset: "
        << (size_of_header + 28) << ", as: UInt32.self)\n";
    out << bl() << "let stream = NPRPC.createStreamManagerBidiStream(streamManager: streamManager, streamId: streamId, buffer: buffer, initialPayloadCapacity: "
        << estimate_stream_initial_payload_capacity(stream_decl->stream_out_type())
        << ", unreliable: " << (fn->is_reliable ? "false" : "true")
        << ", initialCredits: initialCredits"
        << ", serializer: ";
    emit_stream_serializer(stream_decl->stream_out_type(), out);
    out << ", deserializer: ";
    emit_stream_deserializer(stream_decl->stream_in_type(), "remoteEndpoint",
                             out);
    out << ")\n";
    out << bl() << "nprpc_stream_manager_defer_stream_start(streamManager, streamId)\n";

    if (fn->is_throwing()) {
      out << bl() << "switch nprpcProbeStreamInit(\n";
      out << bl() << "  body: { [self] in\n";
      out << bl() << "    try await self." << swift_method_name(fn->name) << "(";
      emit_call_args(out, "reader");
      out << ")\n";
      out << bl() << "  },\n";
      out << bl() << "  installFirstAccess: { stream.reader.onFirstAccess = $0 }\n";
      out << bl() << ") {\n";
      out << bl() << "case .started:\n";
      out << bl() << "  makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Success)\n";
      out << bl() << "case .initError(let error):\n";
      out << bl() << "  do {\n";
      out << bl() << "    throw error\n";
      {
        auto declared_exceptions = fn->exceptions;
        if (declared_exceptions.empty() && fn->ex)
          declared_exceptions.push_back(fn->ex);
        const auto offset = size_of_header;
        for (auto* ex : declared_exceptions) {
          const auto initial_size = offset + ex->size;
          out << bl() << "  } catch let e as " << ex->name << " {\n";
          out << bl() << "    let obuf = buffer\n";
          out << bl() << "    obuf.consume(obuf.size)\n";
          out << bl() << "    obuf.prepare(" << initial_size << ")\n";
          out << bl() << "    obuf.commit(" << initial_size << ")\n";
          out << bl() << "    guard let exData = obuf.data else { return }\n";
          out << bl() << "    marshal_" << ex->name
              << "(buffer: obuf, offset: " << offset << ", data: e)\n";
          out << bl() << "    exData.storeBytes(of: UInt32(obuf.size), toByteOffset: 0, as: UInt32.self)\n";
          out << bl() << "    exData.storeBytes(of: impl.MessageId.Exception.rawValue, toByteOffset: 4, as: UInt32.self)\n";
          out << bl() << "    exData.storeBytes(of: impl.MessageType.Answer.rawValue, toByteOffset: 8, as: UInt32.self)\n";
        }
        out << bl() << "  } catch {\n";
        out << bl() << "    makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Error_Unknown)\n";
        out << bl() << "  }\n";
      }
      out << bl() << "}\n";
    } else {
      out << bl() << "makeSimpleAnswer(buffer: buffer, messageId: impl.MessageId.Success)\n";
      out << bl() << "Task {\n" << bb(false);
      out << bl() << "await " << swift_method_name(fn->name) << "(";
      emit_call_args(out, "reader");
      out << ")\n";
      out << eb() << "\n";
    }
    break;
  }
  default:
    assert(false);
  }
}

// Generate Swift trampolines that C++ bridge will call
void SwiftBuilder::emit_swift_trampolines(AstInterfaceDecl* ifs)
{
  const std::string class_name = swift_type_name(ifs->name);

  out << "\n// MARK: - C Trampolines for Swift Servant\n";
  out << "// These are called from C++ bridge (" << class_name << "_SwiftBridge)\n\n";

  for (auto& fn : ifs->fns) {
    if (fn->uses_fd)
      continue; // no fd support in this (unused) path
    // Generate @_cdecl trampoline
    out << "@_cdecl(\"" << fn->name << "_swift_trampoline\")\n";
    out << "func " << fn->name << "_swift_trampoline(\n";
    out << "  _ servant: UnsafeMutableRawPointer";

    // Parameters - use buffer pointers for complex types
    for (auto& arg : fn->args) {
      out << ",\n  _ " << arg->name << ": ";
      if (needs_marshalling(arg->type)) {
        // Complex types pass buffer pointers
        if (arg->modifier == ArgumentModifier::Out) {
          out << "UnsafeMutableRawPointer";
        } else {
          out << "UnsafeRawPointer";
        }
      } else {
        // Fundamental types pass directly
        if (arg->modifier == ArgumentModifier::Out) {
          out << "UnsafeMutablePointer<";
          emit_type(arg->type, out);
          out << ">";
        } else {
          emit_type(arg->type, out);
        }
      }
    }

    out << "\n) ";

    // Return type only if there's a return value (out params handled via pointers)
    std::vector<AstFunctionArgument*> out_params;
    for (auto& arg : fn->args) {
      if (arg->modifier == ArgumentModifier::Out) {
        out_params.push_back(arg);
      }
    }

    bool has_return = !fn->is_void();

    out << bb();
    out << bl() << "let swiftServant = Unmanaged<" << class_name << "Servant>.fromOpaque(servant).takeUnretainedValue()\n";

    // Unmarshal complex input parameters
    for (auto& arg : fn->args) {
      if (arg->modifier == ArgumentModifier::In && needs_marshalling(arg->type)) {
        if (arg->type->id == FieldType::Struct) {
          auto s = cflat(arg->type);
          out << bl() << "let " << arg->name << "Unmarshaled = unmarshal_" << s->name << "(buffer: " << arg->name << ", offset: 0)\n";
        }
      }
    }

    out << bl() << "do {\n" << bb(false);

    // Call Swift method
    out << bl();
    if (has_return || !out_params.empty()) {
      if ((has_return ? 1 : 0) + out_params.size() > 1) {
        out << "let (";
        bool first = true;
        if (has_return) {
          out << "returnValue";
          first = false;
        }
        for (auto& out_param : out_params) {
          if (!first) out << ", ";
          first = false;
          out << out_param->name << "Value";
        }
        out << ") = ";
      } else if (has_return) {
        out << "let returnValue = ";
      } else {
        out << "let " << out_params[0]->name << "Value = ";
      }
    }

    out << "try swiftServant." << swift_method_name(fn->name) << "(";

    // Only pass in parameters (use unmarshaled versions for complex types)
    bool first = true;
    for (auto& arg : fn->args) {
      if (arg->modifier == ArgumentModifier::In) {
        if (!first) out << ", ";
        first = false;
        out << arg->name << ": ";
        if (needs_marshalling(arg->type)) {
          out << arg->name << "Unmarshaled";
        } else {
          out << arg->name;
        }
      }
    }
    out << ")\n";

    // Marshal/set out parameters
    for (auto& out_param : out_params) {
      if (needs_marshalling(out_param->type)) {
        if (out_param->type->id == FieldType::Struct) {
          auto s = cflat(out_param->type);
          out << bl() << "marshal_" << s->name << "(buffer: " << out_param->name << ", offset: 0, data: " << out_param->name << "Value)\n";
        }
      } else {
        out << bl() << out_param->name << ".pointee = " << out_param->name << "Value\n";
      }
    }

    out << eb() << " catch {\n" << bb(false);
    out << bl() << "// TODO: Propagate Swift error to C++ exception\n";
    out << bl() << "fatalError(\"Error in " << fn->name << ": \\(error)\")\n";
    out << eb();
    out << eb() << "\n\n";
  }
}

void SwiftBuilder::emit_interface(AstInterfaceDecl* ifs)
{
  // Emit protocol and client/servant classes under the current namespace
  emit_arguments_structs([this](AstStructDecl* s) {
    auto [ _, inserted ] = emitted_marshal_structs_.insert(s);
    if (inserted) {
      emit_struct2(s, Target::FunctionArgument);
      emit_marshal_function(s);
      emit_unmarshal_function(s);
    }
  });
  emit_protocol(ifs);
  emit_client_proxy(ifs);
  emit_servant_base(ifs);
  // No longer need C trampolines - pure Swift implementation
}

void SwiftBuilder::emit_field_marshal(AstFieldDecl* f, int& offset, const std::string& data_name)
{
  const std::string field_access = data_name + "." + f->name;

  switch (f->type->id) {
  case FieldType::Fundamental: {
    const auto token = cft(f->type)->token_id;
    const int size = get_fundamental_size(token);
    const int field_offset = align_offset(size, offset, size);

    out << bl() << "buffer.storeBytes(of: " << field_access << ", toByteOffset: offset + " << field_offset << ", as: ";
    emit_fundamental_type(token, out);
    out << ".self)\n";
    break;
  }
  case FieldType::Enum: {
    const int size = get_fundamental_size(cenum(f->type)->token_id);
    const int field_offset = align_offset(size, offset, size);
    out << bl() << "buffer.storeBytes(of: " << field_access << ".rawValue, toByteOffset: offset + " << field_offset << ", as: ";
    emit_fundamental_type(cenum(f->type)->token_id, out);
    out << ".self)\n";
    break;
  }
  case FieldType::String: {
    const int field_offset = align_offset(4, offset, 8);  // ptr + length
    out << bl() << "NPRPC.marshal_string(buffer: buffer, offset: offset + " << field_offset << ", string: " << field_access << ")\n";
    break;
  }
  case FieldType::Struct: {
    auto nested = cflat(f->type);
    const int field_offset = align_offset(nested->align, offset, nested->size);
    out << bl() << "marshal_" << nested->name << "(buffer: buffer, offset: offset + " << field_offset << ", data: " << field_access << ")\n";
    break;
  }
  case FieldType::Fd: {
    // The index of a descriptor the proxy or dispatch attached.
    const int field_offset = align_offset(4, offset, 4);
    out << bl() << "buffer.storeBytes(of: " << field_access << ", toByteOffset: offset + " << field_offset << ", as: UInt32.self)\n";
    break;
  }
  case FieldType::Object: {
    const int field_offset = align_offset(align_of_object, offset, size_of_object);
    out << bl() << "detail.marshal_ObjectId(buffer: buffer, offset: offset + " << field_offset << ", data: " << field_access << ".data)\n";
    break;
  }
  case FieldType::Array: {
    auto wt = cwt(f->type)->real_type();
    auto arr = static_cast<AstArrayDecl*>(f->type);
    auto [v_size, v_align] = get_type_size_align(f->type);
    auto [ut_size, ut_align] = get_type_size_align(wt);
    const int field_offset = align_offset(v_align, offset, v_size);

    // Check array size and warn if mismatch, then copy only what fits
    out << bl() << "if " << field_access << ".count != " << arr->length << " {\n" << bb(false);
    out << bl() << "print(\"Warning: Array field '" << f->name << "' has invalid size: expected " << arr->length << ", got \\(" << field_access << ".count). Copying only \\(min(" << field_access << ".count, " << arr->length << ")) elements.\")\n";
    out << eb();
    const std::string count_name = make_unique_variable_name("actualCount");
    out << bl() << "let " << count_name << " = min(" << field_access << ".count, " << arr->length << ")\n";

    if (is_fundamental(wt)) {
      out << bl() << "NPRPC.marshal_fundamental_array(buffer: buffer, offset: offset + " << field_offset << ", array: " << field_access << ", count: " << count_name << ")\n";
    } else if (wt->id == FieldType::String) {
      out << bl() << "NPRPC.marshal_string_array(buffer: buffer, offset: offset + " << field_offset << ", stringArray: " << field_access << ", count: " << count_name << ")\n";
    } else {
      auto flat_struct = cflat(wt);
      std::string type_name = flat_struct ? flat_struct->name : "<unknown>";
      out << bl() << "for i in 0..<" << count_name << " " << bb();
      out << bl() << "marshal_" << type_name << "(buffer: buffer, offset: offset + " << field_offset << " + i * " << ut_size << ", data: " << field_access << "[i])\n";
      out << eb();
    }
    break;
  }
  case FieldType::Vector: {
    auto wt = cwt(f->type)->real_type();
    auto [v_size, v_align] = get_type_size_align(f->type);
    auto [ut_size, ut_align] = get_type_size_align(wt);
    const int field_offset = align_offset(v_align, offset, v_size);

    if (is_fundamental(wt)) {
      out << bl() << "NPRPC.marshal_fundamental_vector(buffer: buffer, offset: offset + " << field_offset << ", vector: " << field_access << ")\n";
    } else if (wt->id == FieldType::Struct) {
      auto flat_struct = cflat(wt);
      std::string type_name = flat_struct ? flat_struct->name : "<unknown>";
      out << bl() << "NPRPC.marshal_struct_vector(buffer: buffer, offset: offset + " << field_offset << ", vector: " << field_access << ", elementSize: " << ut_size << ", elementAlignment: " << ut_align << ") { buf, off, elem in\n";
      out << bl() << "  marshal_" << type_name << "(buffer: buf, offset: off, data: elem)\n";
      out << bl() << "}\n";
    } else if (wt->id == FieldType::Variant) {
      // Each element is the variant's 8-byte slot (discriminant + arm offset),
      // so the struct vector's layout and the variant's own marshal do it.
      out << bl() << "NPRPC.marshal_struct_vector(buffer: buffer, offset: offset + " << field_offset << ", vector: " << field_access << ", elementSize: " << ut_size << ", elementAlignment: " << ut_align << ") { buf, off, elem in\n";
      out << bl() << "  marshal_" << cvar(wt)->name << "(buffer: buf, offset: off, data: elem)\n";
      out << bl() << "}\n";
    } else if (wt->id == FieldType::String) {
      out << bl() << "NPRPC.marshal_string_vector(buffer: buffer, offset: offset + " << field_offset << ", vector: " << field_access << ")\n";
    } else {
      throw std::runtime_error("Not yet supported vector element type for marshalling: " + std::to_string(static_cast<int>(wt->id)));
    }
    break;
  }
  case FieldType::Optional: {
    auto wt = cwt(f->type)->real_type();
    auto [v_size, v_align] = get_type_size_align(f->type);
    const int field_offset = align_offset(v_align, offset, v_size);

    out << bl() << "if let value = " << field_access << " {\n" << bb(false);

    if (wt->id == FieldType::Fundamental) {
      out << bl() << "NPRPC.marshal_optional_fundamental(buffer: buffer, offset: offset + " << field_offset << ", value: value)\n";
    } else if (wt->id == FieldType::Struct) {
      auto flat_struct = cflat(wt);
      out << bl() << "NPRPC.marshal_optional_struct(buffer: buffer, offset: offset + " << field_offset << ", value: value) { buf, off in\n";
      out << bb(false);
      out << bl() << "marshal_" << flat_struct->name << "(buffer: buf, offset: off, data: value)\n";
      out << eb();
    } else if (wt->id == FieldType::String) {
      out << bl() << "NPRPC.marshal_optional_struct(buffer: buffer, offset: offset + " << field_offset << ", value: value) { buf, off in\n";
      out << bb(false);
      out << bl() << "NPRPC.marshal_string(buffer: buf, offset: off, string: value)\n";
      out << eb();
    } else if (wt->id == FieldType::Enum) {
      out << bl() << "NPRPC.marshal_optional_fundamental(buffer: buffer, offset: offset + " << field_offset << ", value: value.rawValue)\n";
    } else if (wt->id == FieldType::Vector || wt->id == FieldType::Array) {
      const std::string container_type = (wt->id == FieldType::Vector) ? "vector" : "array";
      auto real_elem_type = cwt(wt)->real_type();
      auto [ut_size, ut_align] = get_type_size_align(real_elem_type);
      if (is_fundamental(real_elem_type)) {
        out << bl() << "NPRPC.marshal_optional_struct(buffer: buffer, offset: offset + " << field_offset << ", value: value) { buf, off in\n";
        out << bb(false);
        out << bl() << "NPRPC.marshal_fundamental_" << container_type << "(buffer: buf, offset: off, " << container_type << ": value)\n";
        out << eb();
      } else if (real_elem_type->id == FieldType::Struct) {
        out << bl() << "NPRPC.marshal_optional_struct(buffer: buffer, offset: offset + " << field_offset << ", value: value) { buf, off in\n";
        out << bb(false);
        out << bl() << "NPRPC.marshal_struct_" << container_type << "(buffer: buf, offset: off, " << container_type << ": value, elementSize: " << ut_size << ", elementAlignment: " << ut_align << ") { eb, eo, elem in\n";
        out << bl() << "marshal_" << cflat(real_elem_type)->name << "(buffer: eb, offset: eo, data: elem)\n";
        out << eb();
      } else {
        out << bl() << "// TODO: Optional vector/array of complex type\n";
      }
    } else {
      out << bl() << "// TODO: Optional of type " << static_cast<int>(wt->id) << "\n";
    }
    out << eb(false) << bl() << "} else {\n" << bb(false);
    out << bl() << "buffer.storeBytes(of: UInt32(0), toByteOffset: offset + " << field_offset << ", as: UInt32.self)\n";
    out << eb();
    break;
  }
  case FieldType::Alias: {
    auto real_type = calias(f->type)->get_real_type();
    auto temp_field = *f;
    temp_field.type = real_type;
    emit_field_marshal(&temp_field, offset, data_name);
    return;
  }
  case FieldType::Variant: {
    auto* v = cvar(f->type);
    const int field_offset = align_offset(4, offset, 8);
    out << bl() << "marshal_" << v->name << "(buffer: buffer, offset: offset + "
        << field_offset << ", data: " << field_access << ")\n";
    break;
  }
  default:
    out << bb() << "// TODO: marshal field " << f->name << " (type " << static_cast<int>(f->type->id) << ")\n";
  }
}

void SwiftBuilder::emit_marshal_function(AstStructDecl* s)
{
  // In Swift, exception structs already include __ex_id, so we use the struct name directly
  std::string data_type = s->name;

  assert(s->nm);
  const bool in_namespace = !s->nm->is_root(*ctx_);

  // Check if this is an internal marshalling struct (e.g., foo_M1, foo_M2)
  // These should be fileprivate, not public
  const char* visibility = s->internal ? "fileprivate " : "public ";

  out << "\n" << bl() << "// MARK: - Marshal " << s->name << "\n";
  out << bl() << visibility << (in_namespace ? "static " : "") << "func marshal_" << s->name << "(buffer: FlatBuffer, offset: Int, data: " << data_type << ") ";
  out << bb();

  int current_offset = 0;
  for (auto field : s->fields) {
    if (s->is_exception() && field->name == "__ex_id") {
      // Special handling for exception ID field - write the exception ID instead of marshaling from data
      out << bl() << "buffer.storeBytes(of: UInt32(" << s->exception_id << "), toByteOffset: offset + " << current_offset << ", as: UInt32.self)\n";
      current_offset += 4; // __ex_id is always a UInt32
      continue;
    }
    emit_field_marshal(field, current_offset, "data");
  }

  out << eb();
}

void SwiftBuilder::emit_field_unmarshal(AstFieldDecl* f, int& offset, const std::string& result_name, bool has_endpoint)
{
  const std::string field_name = result_name + "." + f->name;

  switch (f->type->id) {
  case FieldType::Fundamental: {
    const auto token = cft(f->type)->token_id;
    const int size = get_fundamental_size(token);
    const int field_offset = align_offset(size, offset, size);

    out << bl() << field_name << " = buffer.load(fromByteOffset: offset + " << field_offset << ", as: ";
    emit_fundamental_type(token, out);
    out << ".self)\n";
    break;
  }
  case FieldType::Enum: {
    const int size = get_fundamental_size(cenum(f->type)->token_id);
    const int field_offset = align_offset(size, offset, size);
    out << bl() << field_name << " = " << cenum(f->type)->name << "(rawValue: buffer.load(fromByteOffset: offset + " << field_offset << ", as: ";
    emit_fundamental_type(cenum(f->type)->token_id, out);
    out << ".self))!\n";
    break;
  }
  case FieldType::String: {
    const int field_offset = align_offset(4, offset, 8);
    out << bl() << field_name << " = NPRPC.unmarshal_string(buffer: buffer, offset: offset + " << field_offset << ")\n";
    break;
  }
  case FieldType::Struct: {
    auto nested = cflat(f->type);
    const int field_offset = align_offset(nested->align, offset, nested->size);
    if (has_endpoint && contains_object(f->type)) {
      out << bl() << field_name << " = try unmarshal_" << nested->name << "(buffer: buffer, offset: offset + " << field_offset << ", endpoint: endpoint)\n";
    } else {
      out << bl() << field_name << " = unmarshal_" << nested->name << "(buffer: buffer, offset: offset + " << field_offset << ")\n";
    }
    break;
  }
  case FieldType::Fd: {
    const int field_offset = align_offset(4, offset, 4);
    out << bl() << field_name << " = buffer.load(fromByteOffset: offset + " << field_offset << ", as: UInt32.self)\n";
    break;
  }
  case FieldType::Object: {
    const int field_offset = align_offset(align_of_object, offset, size_of_object);
    if (has_endpoint) {
      out << bl() << field_name << " = try NPRPC.unmarshal_object_proxy(buffer: buffer, offset: offset + " << field_offset << ", endpoint: endpoint)\n";
    } else {
      out << bl() << field_name << " = NPRPC.unmarshal_object_id(buffer: buffer, offset: offset + " << field_offset << ")\n";
    }
    break;
  }
  case FieldType::Array: {
    auto wt = cwt(f->type)->real_type();
    auto arr = static_cast<AstArrayDecl*>(f->type);
    auto [v_size, v_align] = get_type_size_align(f->type);
    auto [ut_size, ut_align] = get_type_size_align(wt);
    const int field_offset = align_offset(v_align, offset, v_size);

    if (is_fundamental(wt)) {
      out << bl() << field_name << " = NPRPC.unmarshal_fundamental_array(buffer: buffer, offset: offset + " << field_offset << ", count: " << arr->length << ")\n";
    } else if (wt->id == FieldType::String) {
      out << bl() << field_name << " = NPRPC.unmarshal_string_array(buffer: buffer, offset: offset + " << field_offset << ", count: " << arr->length << ")\n";
    } else {
      out << bl() << field_name << " = (0..<" << arr->length << ").map { i in\n" <<  bb(false);
      out << bl() << "unmarshal_" << cflat(wt)->name << "(buffer: buffer, offset: offset + " << field_offset << " + i * " << ut_size << ")\n";
      out << eb();
    }
    break;
  }
  case FieldType::Vector: {
    auto wt = cwt(f->type)->real_type();
    auto [v_size, v_align] = get_type_size_align(f->type);
    auto [ut_size, ut_align] = get_type_size_align(wt);
    const int field_offset = align_offset(v_align, offset, v_size);

    if (is_fundamental(wt)) {
      out << bl() << field_name << " = NPRPC.unmarshal_fundamental_vector(buffer: buffer, offset: offset + " << field_offset << ")\n";
    } else if (wt->id == FieldType::String) {
      out << bl() << field_name << " = NPRPC.unmarshal_string_vector(buffer: buffer, offset: offset + " << field_offset << ")\n";
    } else if (wt->id == FieldType::Struct || wt->id == FieldType::Variant) {
      const std::string& element = wt->id == FieldType::Variant
                                       ? cvar(wt)->name
                                       : cflat(wt)->name;
      out << bl() << field_name << " = NPRPC.unmarshal_struct_vector(buffer: buffer, offset: offset + " << field_offset << ", elementSize: " << ut_size << ") { buf, off in\n";
      out << bl() << "  unmarshal_" << element << "(buffer: buf, offset: off)\n";
      out << bl() << "}\n";
    } else {
      // Was the fall-through for everything, and `cflat` asserts on anything
      // that is not a struct — a vector of vectors, say.
      throw std::runtime_error("Not yet supported vector element type for unmarshalling: " + std::to_string(static_cast<int>(wt->id)));
    }
    break;
  }
  case FieldType::Optional: {
    auto wt = cwt(f->type)->real_type();
    auto [v_size, v_align] = get_type_size_align(f->type);
    const int field_offset = align_offset(v_align, offset, v_size);

    out << bl() << "if buffer.load(fromByteOffset: offset + " << field_offset << ", as: UInt32.self) != 0 {\n" << bb(false);
    if (wt->id == FieldType::Fundamental) {
      out << bl() << field_name << " = NPRPC.unmarshal_optional_fundamental(buffer: buffer, offset: offset + " << field_offset << ")\n";
    } else if (wt->id == FieldType::Struct) {
      out << bl() << field_name << " = NPRPC.unmarshal_optional_struct(buffer: buffer, offset: offset + " << field_offset << ") { buf, off in\n" << bb(false);
      out << bl() << "return unmarshal_" << cflat(wt)->name << "(buffer: buf, offset: off)\n";
      out << eb();
    } else if (wt->id == FieldType::String) {
      out << bl() << field_name << " = NPRPC.unmarshal_optional_struct(buffer: buffer, offset: offset + " << field_offset << ") { buf, off in\n" << bb(false);
      out << bl() << "NPRPC.unmarshal_string(buffer: buf, offset: off)\n";
      out << eb();
    } else if (wt->id == FieldType::Enum) {
      out << bl() << field_name << " = NPRPC.unmarshal_optional_struct(buffer: buffer, offset: offset + " << field_offset << ") { buf, off in\n" << bb(false);
      out << bl() << cenum(wt)->name << "(rawValue: buf.load(fromByteOffset: off, as: ";
      emit_fundamental_type(cenum(wt)->token_id, out);
      out << ".self))!\n" << eb(false) << bl() << "}\n";
    } else if (wt->id == FieldType::Vector || wt->id == FieldType::Array) {
      auto real_elem_type = cwt(wt)->real_type();
      auto [ut_size, ut_align] = get_type_size_align(real_elem_type);
      if (is_fundamental(real_elem_type)) {
        out << bl() << field_name << " = NPRPC.unmarshal_optional_struct(buffer: buffer, offset: offset + " << field_offset << ") { buf, off in\n" << bb(false);
        out << bl() << "NPRPC.unmarshal_fundamental_vector(buffer: buf, offset: off)\n";
        out << eb();
      } else if (real_elem_type->id == FieldType::Struct) {
        out << bl() << field_name << " = NPRPC.unmarshal_optional_struct(buffer: buffer, offset: offset + " << field_offset << ") { buf, off in\n" << bb(false);
        out << bl() << "NPRPC.unmarshal_struct_vector(buffer: buf, offset: off, elementSize: " << ut_size << ") { eb, eo in\n";
        out << bl() << "unmarshal_" << cflat(real_elem_type)->name << "(buffer: eb, offset: eo)\n";
        out << eb();
      } else {
        out << bl() << "// TODO: Optional vector/array of complex type\n";
      }
    } else {
      out << bl() << "// TODO: Optional of type " << static_cast<int>(wt->id) << "\n";
    }
    out << eb(false);
    out << bl() << "} else {\n" << bb(false);
    out << bl() << field_name << " = nil\n";
    out << eb();
    break;
  }
  case FieldType::Alias: {
    auto real_type = calias(f->type)->get_real_type();
    auto temp_field = *f;
    temp_field.type = real_type;
    emit_field_unmarshal(&temp_field, offset, result_name, has_endpoint);
    return;
  }
  case FieldType::Variant: {
    auto* v = cvar(f->type);
    const int field_offset = align_offset(4, offset, 8);
    out << bl() << field_name << " = unmarshal_" << v->name
        << "(buffer: buffer, offset: offset + " << field_offset << ")\n";
    break;
  }
  default:
    out << bb() << "// TODO: unmarshal field " << f->name << " (type " << static_cast<int>(f->type->id) << ")\n";
  }
}

void SwiftBuilder::emit_unmarshal_function(AstStructDecl* s)
{
  // Check if any field contains objects
  bool has_objects = false;
  for (auto field : s->fields) {
    if (contains_object(field->type)) {
      has_objects = true;
      break;
    }
  }

  assert(s->nm);
  const bool in_namespace = !s->nm->is_root(*ctx_);
  const char* visibility = s->internal ? "fileprivate " : "public ";

  auto it = std::find(payload_safety_types_.begin(), payload_safety_types_.end(), s);
  const auto check_index = std::distance(payload_safety_types_.begin(), it);
  if (it == payload_safety_types_.end())
    payload_safety_types_.push_back(s);
  out << "\n" << bl() << "/// Decode a bounded payload, rejecting malformed or incompatible wire data.\n";
  out << bl() << visibility << (in_namespace ? "static " : "") << "func unmarshal_" << s->name
      << "(buffer: UnsafeRawPointer, bufferSize: Int, offset: Int";
  if (has_objects) out << ", endpoint: NPRPCEndpoint";
  out << ") throws -> " << s->name << " " << bb();
  out << bl() << "guard check_payload_" << check_index
      << "(buffer: buffer, bufferSize: bufferSize, offset: offset) else { "
      << "throw NPRPC.BufferError(message: \"Invalid " << s->name
      << " payload (malformed data or incompatible IDL contract)\") }\n";
  out << bl() << "return " << (has_objects ? "try " : "") << "unmarshal_" << s->name
      << "(buffer: buffer, offset: offset";
  if (has_objects) out << ", endpoint: endpoint";
  out << ")\n" << eb() << "\n";
  out << "\n" << bl() << "// MARK: - Unmarshal " << s->name << "\n";
  out << bl() << "/// Requires a validated payload; use the bufferSize overload for received bytes.\n";
  out << bl() << visibility << (in_namespace ? "static " : "") << "func unmarshal_" << s->name << "(buffer: UnsafeRawPointer, offset: Int";
  if (has_objects) {
    out << ", endpoint: NPRPCEndpoint";
  }
  out << ")";
  if (has_objects) {
    out << " throws";
  }
  out << " -> " << s->name << " ";
  out << bb();

  // Create struct with default values (fields have defaults from emit_struct2)
  if (s->is_exception() && s->fields.size() == 1) {
    out << bl() << "return " << s->name << "()\n";
    out << eb() << "\n";
    return;
  }

  out << bl() << "var result = " << s->name << "()\n";
  int current_offset = s->is_exception() ? 4 : 0; // Start after __ex_id for exceptions
  for (auto field : s->fields) {
    if (s->is_exception() && field->name == "__ex_id") {
      // Skip __ex_id field for exceptions - it's handled separately
      continue;
    }
    emit_field_unmarshal(field, current_offset, "result", has_objects);
  }

  out << bl() << "return result\n";
  out << eb() << "\n";
}

// Emit safety checks for a type recursively
void SwiftBuilder::emit_safety_checks_r(AstTypeDecl* type, const std::string& op, int offset, bool top_type)
{
  switch (type->id) {
  case FieldType::Struct: {
    auto s = cflat(type);

    if (top_type) {
      out << bl() << "guard NPRPC.check_struct_bounds(bufferSize: bufferSize, offset: " << op << ", structSize: " << s->size << "), NPRPC.check_alignment(buffer: buffer, offset: " << op << ", alignment: " << s->align << ") else { return false }\n";
    }

    // Flat structs can still contain enums and booleans that need validation.
    int field_offset = 0;
    for (auto field : s->fields) {
      auto ftr = field->type;
      if (ftr->id == FieldType::Alias)
        ftr = calias(ftr)->get_real_type();

      auto [f_size, f_align] = get_type_size_align(ftr);
      int aligned_offset = align_offset(f_align, field_offset, f_size);
      if (ftr->id == FieldType::Vector || ftr->id == FieldType::Array ||
          ftr->id == FieldType::String || ftr->id == FieldType::Optional ||
          ftr->id == FieldType::Struct || ftr->id == FieldType::Object ||
          ftr->id == FieldType::Variant || ftr->id == FieldType::Enum ||
          (ftr->id == FieldType::Fundamental && cft(ftr)->token_id == TokenId::Boolean))
      {
        std::string field_op = op + " + " + std::to_string(aligned_offset);
        emit_safety_checks_r(ftr, field_op, aligned_offset, ftr->id != FieldType::Struct);
      }
    }
    break;
  }

  case FieldType::Fundamental:
  case FieldType::Enum: {
    const auto token = type->id == FieldType::Enum ? cenum(type)->token_id : cft(type)->token_id;
    const auto size = get_fundamental_size(token);
    out << bl() << "guard NPRPC.check_struct_bounds(bufferSize: bufferSize, offset: " << op
        << ", structSize: " << size << "), NPRPC.check_alignment(buffer: buffer, offset: " << op
        << ", alignment: " << size << ") else { return false }\n";
    if (type->id == FieldType::Enum) {
      auto* e = cenum(type);
      out << bl() << "guard " << ns(e->nm) << e->name << "(rawValue: buffer.load(fromByteOffset: "
          << op << ", as: ";
      emit_fundamental_type(token, out);
      out << ".self)) != nil else { return false }\n";
    } else if (token == TokenId::Boolean) {
      out << bl() << "guard buffer.load(fromByteOffset: " << op << ", as: UInt8.self) <= 1 else { return false }\n";
    }
    break;
  }

  case FieldType::String:
    out << bl() << "guard NPRPC.check_string_bounds(buffer: buffer, bufferSize: bufferSize, offset: " << op << ") else { return false }\n";
    break;

  case FieldType::Vector: {
    auto wt = cwt(type)->type;
    auto [elem_size, elem_align] = get_type_size_align(wt);

    out << bl() << "guard NPRPC.check_vector_bounds(buffer: buffer, bufferSize: bufferSize, offset: " << op << ", elementSize: " << elem_size << ", elementAlignment: " << elem_align << ") else { return false }\n";

    auto* real = wt->id == FieldType::Alias ? calias(wt)->get_real_type() : wt;
    if (real->id == FieldType::Fundamental && cft(real)->token_id != TokenId::Boolean)
      break;

    // For non-flat element types, need to check each element  
    out << bl() << "do {\n" << bb(false);
    out << bl() << "let relOffset = Int(buffer.load(fromByteOffset: " << op << ", as: UInt32.self))\n";
    out << bl() << "let count = Int(buffer.load(fromByteOffset: " << op << " + 4, as: UInt32.self))\n";
    out << bl() << "let dataOffset = " << op << " + relOffset\n";
    out << bl() << "guard count == 0 || dataOffset % " << elem_align << " == 0 else { return false }\n";
    out << bl() << "for i in 0..<count {\n" << bb(false);
    out << bl() << "let elemOffset = dataOffset + i * " << elem_size << "\n";
    emit_safety_checks_r(wt, "elemOffset", 0, true);
    out << eb(false) << bl() << "}\n";
    out << eb(false) << bl() << "}\n";
    break;
  }

  case FieldType::Optional: {
    auto wt = cwt(type)->type;
    auto [elem_size, elem_align] = get_type_size_align(wt);

    out << bl() << "guard NPRPC.check_optional_bounds(buffer: buffer, bufferSize: bufferSize, offset: " << op << ", valueSize: " << elem_size << ", valueAlignment: " << elem_align << ") else { return false }\n";

    // If present, check the value
    out << bl() << "do {\n" << bb(false);
    out << bl() << "let relOffset = Int(buffer.load(fromByteOffset: " << op << ", as: UInt32.self))\n";
    out << bl() << "if relOffset != 0 {\n" << bb(false);
    out << bl() << "let valueOffset = " << op << " + relOffset\n";
    emit_safety_checks_r(wt, "valueOffset", 0, true);
    out << eb(false) << bl() << "}\n";
    out << eb(false) << bl() << "}\n";
    break;
  }

  case FieldType::Array: {
    auto arr = static_cast<AstArrayDecl*>(type);
    auto wt = cwt(type)->real_type();
    
    const auto [array_size, array_align] = get_type_size_align(type);
    out << bl() << "guard NPRPC.check_struct_bounds(bufferSize: bufferSize, offset: " << op
        << ", structSize: " << array_size << "), NPRPC.check_alignment(buffer: buffer, offset: "
        << op << ", alignment: " << array_align << ") else { return false }\n";
    if (wt->id == FieldType::Fundamental && cft(wt)->token_id != TokenId::Boolean)
      break;

    // Check each element of fixed-size array
    auto [elem_size, elem_align] = get_type_size_align(wt);
    out << bl() << "for i in 0..<" << arr->length << " {\n" << bb(false);
    out << bl() << "let elemOffset = " << op << " + i * " << elem_size << "\n";
    emit_safety_checks_r(wt, "elemOffset", 0, true);
    out << eb(false) << bl() << "}\n";
    break;
  }

  case FieldType::Variant: {
    auto* v = cvar(type);
    out << bl() << "guard NPRPC.check_struct_bounds(bufferSize: bufferSize, offset: " << op << ", structSize: 8), (" << op << ") % 4 == 0, NPRPC.check_alignment(buffer: buffer, offset: " << op << ", alignment: 4) else { return false }\n";
    out << bl() << "do {\n" << bb(false);
    out << bl() << "let kind = buffer.load(fromByteOffset: " << op << ", as: UInt32.self)\n";
    out << bl() << "let relOffset = Int(buffer.load(fromByteOffset: " << op << " + 4, as: UInt32.self))\n";
    // Unlike an optional, a variant must always have an arm payload.
    out << bl() << "guard relOffset != 0 else { return false }\n";
    out << bl() << "let armOffset = " << op << " + 4 + relOffset\n";
    out << bl() << "switch kind {\n" << bb(false);
    for (size_t i = 0; i < v->arms.size(); ++i) {
      auto* arm_type = v->arms[i].type;
      auto [arm_size, arm_align] = get_type_size_align(arm_type);
      out << bl() << "case " << i << ":\n" << bb(false);
      out << bl() << "guard NPRPC.check_struct_bounds(bufferSize: bufferSize, offset: armOffset, structSize: " << arm_size << "), armOffset % " << arm_align << " == 0, NPRPC.check_alignment(buffer: buffer, offset: armOffset, alignment: " << arm_align << ") else { return false }\n";
      emit_safety_checks_r(arm_type, "armOffset", 0, false);
      out << eb(false);
    }
    out << bl() << "default: return false\n";
    out << eb(false) << bl() << "}\n";
    out << eb(false) << bl() << "}\n";
    break;
  }

  case FieldType::Alias: {
    auto real_type = calias(type)->get_real_type();
    emit_safety_checks_r(real_type, op, offset, top_type);
    break;
  }

  case FieldType::Object:
    emit_safety_checks_r(ctx_->builtin_types_info_.object_id_struct, op, offset, false);
    break;

  default:
    break;
  }
}

// Emit check functions for all untrusted interfaces
void SwiftBuilder::emit_safety_checks()
{
  for (size_t i = 0; i < payload_safety_types_.size(); ++i) {
    out << "\nfileprivate func check_payload_" << i
        << "(buffer: UnsafeRawPointer, bufferSize: Int, offset: Int) -> Bool " << bb();
    emit_safety_checks_r(payload_safety_types_[i], "offset", 0, true);
    out << bl() << "return true\n";
    out << eb() << "\n";
  }
  std::set<struct_id_t> emitted;
  for (auto ifs : ctx_->interfaces) {
    for (auto fn : ifs->fns) {
      for (auto* s : {fn->in_s, fn->out_s}) {
        if (!s || !emitted.emplace(s->get_function_struct_id()).second)
          continue;
        out << "\n" << bl() << "fileprivate func check_" << make_safety_check_name(s)
            << "(buffer: UnsafeRawPointer, bufferSize: Int, offset: Int) -> Bool " << bb();
        emit_safety_checks_r(s, "offset", 0, true);
        out << bl() << "return true\n";
        out << eb() << "\n";
      }
    }
  }
}

void SwiftBuilder::emit_namespace_begin()
{
  auto ns = ctx_->nm_cur();
  if (!ns->name().empty()) {
    out << bl() << "public enum " << ns->name() << " " << bb();
  }
}

void SwiftBuilder::emit_namespace_end()
{
  auto ns = ctx_->nm_cur();
  if (!ns->name().empty()) {
    out << eb() << "\n";
  }
}

void SwiftBuilder::finalize()
{
  if (out.str().empty())
    return;

  // Emit safety check functions for untrusted interfaces at file scope
  emit_safety_checks();

  // Write to output file - use IDL filename (like C++) not module name
  auto output_file = out_dir_ / (ctx_->current_file() + ".swift");

  std::ofstream ofs(output_file);
  if (!ofs) {
    throw std::runtime_error("Failed to open output file: " +
                             output_file.string());
  }

  // Swift file header
  ofs << "// Generated by npidl compiler\n";
  ofs << "// DO NOT EDIT - all changes will be lost\n\n";
  // Only import NPRPC for files not in the NPRPC module itself
  // nprpc_base and nprpc_nameserver are part of NPRPC module
  const auto& filename = ctx_->current_file();
  if (!ctx_->is_enum_only() && filename != "nprpc_base" &&
      filename != "nprpc_nameserver")
    ofs << "import NPRPC\n\n";

  ofs << out.str();

  // Emit throwException function at file scope (outside any namespace enum)
  auto& exs = ctx_->exceptions;
  if (!exs.empty()) {
    ofs << "\n// MARK: - Exception Handling\n";
    ofs << "fileprivate func " << ctx_->current_file()
        << "_throwException(buffer: FlatBuffer) -> any Error {\n";
    ofs << "  guard let data = buffer.constData else {\n";
    ofs << "    return RuntimeError(message: \"Failed to read exception data\")\n";
    ofs << "  }\n";
    ofs << "  let exId = data.load(fromByteOffset: " << size_of_header
        << ", as: UInt32.self)\n";
    ofs << "  switch exId {\n";

    for (auto ex : exs) {
      ofs << "  case " << ex->exception_id << ":\n";
      ofs << "    return " << ns(ex->nm) << "unmarshal_" << ex->name
          << "(buffer: data, offset: " << size_of_header << ")\n";
    }

    ofs << "  default:\n";
    ofs << "    return RuntimeError(message: \"Unknown exception id: \\(exId)\")\n";
    ofs << "  }\n";
    ofs << "}\n";
  }
}

} // namespace npidl::builders
