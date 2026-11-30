// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

#pragma once

#include "builder.hpp"
#include "arguments_builder.hpp"
#include <filesystem>
#include <sstream>


namespace npidl::builders {

class SwiftBuilder : public Builder
{
public:
  struct _ns {
    const SwiftBuilder& builder;
    Namespace* nm;
  };

private:
  friend std::ostream& operator<<(std::ostream&, const SwiftBuilder::_ns&);

  std::filesystem::path out_dir_;
  std::stringstream out;

  std::unordered_set<AstStructDecl*> emitted_marshal_structs_;
  std::vector<AstTypeDecl*> payload_safety_types_;

  // Helper methods for type emission
  void emit_type(AstTypeDecl* type, std::ostream& os);
  // As emit_type, but an fd is the type the API hands out (UniqueFD), or
  // for a proxy's in-parameter the borrowed Int32.
  void emit_api_type(AstTypeDecl* type, std::ostream& os, bool proxy_in);
  void emit_fundamental_type(TokenId id, std::ostream& os);
  void emit_parameter_type(AstFunctionArgument* arg, std::ostream& os);
  void emit_stream_reader_type(AstTypeDecl* type, std::ostream& os);
  void emit_stream_writer_type(AstTypeDecl* type, std::ostream& os);
  void emit_stream_bidi_type(AstTypeDecl* write_type, AstTypeDecl* read_type,
                             std::ostream& os);
  void emit_stream_proxy_return_type(AstFunctionDecl* fn, std::ostream& os);
  void emit_stream_serializer(AstTypeDecl* type, std::ostream& os);
  void emit_stream_deserializer(AstTypeDecl* type,
                                const std::string& endpoint_expr,
                                std::ostream& os);
  int estimate_stream_initial_payload_capacity(AstTypeDecl* type) const;
  void emit_wire_marshal(AstTypeDecl* type, std::ostream& os, std::string_view buffer,
                         std::string_view offset, std::string_view value);
  void emit_array_marshal(AstArrayDecl* array, std::ostream& os, std::string_view buffer,
                          std::string_view offset, std::string_view value, std::string_view count);
  void emit_wire_unmarshal(AstTypeDecl* type, std::ostream& os, std::string_view buffer,
                           std::string_view offset, std::string_view endpoint);
  
  // Struct/Exception generation
  void emit_struct2(AstStructDecl* s, Target target);
  void emit_field(AstFieldDecl* f, std::ostream& os);
  
  // Interface/Protocol generation
  void emit_protocol(AstInterfaceDecl* ifs);
  void emit_client_proxy(AstInterfaceDecl* ifs);
  void emit_client_stream_method(AstInterfaceDecl* ifs, AstFunctionDecl* fn);  // Streaming method in client proxy
  void emit_servant_base(AstInterfaceDecl* ifs);
  void emit_servant_stream_dispatch(AstInterfaceDecl* ifs, AstFunctionDecl* fn);  // Streaming method dispatch in servant
  void emit_swift_trampolines(AstInterfaceDecl* ifs);  // C trampolines for Swift servants
  
  // Marshalling support
  void emit_marshal_function(AstStructDecl* s);
  void emit_unmarshal_function(AstStructDecl* s);
  void emit_field_marshal(AstFieldDecl* f, int& offset, const std::string& data_name);
  void emit_field_unmarshal(AstFieldDecl* f, int& offset, const std::string& result_name);
  
  // Safety checks for untrusted input
  void emit_safety_checks();  // Emit all check functions for untrusted interfaces
  void emit_safety_checks_r(AstTypeDecl* type, const std::string& op, int offset, bool top_type);
  
  // Utilities
  _ns ns(Namespace* nm) const;
  std::string swift_type_name(const std::string& name) const;
  std::string swift_method_name(const std::string& name) const;
  
  auto emit_type(AstTypeDecl* type)
  {
    return OstreamWrapper{
        [type, this](std::ostream& os) { this->emit_type(type, os); }};
  }

public:
  // C++ bridge generation (called from CppBuilder)
  virtual void emit_constant(const std::string& name, AstNumber* number) override;
  virtual void emit_struct(AstStructDecl* s) override;
  virtual void emit_exception(AstStructDecl* s) override;
  virtual void emit_namespace_begin() override;
  virtual void emit_namespace_end() override;
  virtual void emit_interface(AstInterfaceDecl* ifs) override;
  virtual void emit_using(AstAliasDecl* u) override;
  virtual void emit_enum(AstEnumDecl* e) override;
  virtual void emit_variant(AstVariantDecl* v) override;
  virtual void finalize() override;
  virtual Builder* clone(Context* ctx) const override
  {
    return new SwiftBuilder(ctx, out_dir_);
  }

  SwiftBuilder(Context* ctx, std::filesystem::path out_dir);
};

} // namespace npidl::builders
