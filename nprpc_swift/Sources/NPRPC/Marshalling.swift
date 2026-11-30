// Copyright (c) 2021-2025, Nikita Pennie <nikitapnn1@gmail.com>
// SPDX-License-Identifier: MIT

// Marshalling helper functions for generated Swift code

import Foundation

// MARK: - String Marshalling

/// Marshal a Swift String as a flat vector of UTF-8 bytes (offset + count + payload).
/// Uses the string's contiguous UTF-8 storage when available — no intermediate `Array`.
@inline(__always)
public func marshal_string(buffer: FlatBuffer, offset: Int, string: String) {
    // `withUTF8` is mutating (may re-encode into a contiguous buffer in-place).
    var s = string
    s.withUTF8 { utf8 in
        let count = utf8.count
        let dataOffset = _alloc(
            buffer: buffer, vectorOffset: offset, count: count, elementSize: 1, align: 1)
        guard count > 0, let base = utf8.baseAddress else { return }
        guard let data = buffer.data else { return }
        data.advanced(by: dataOffset).copyMemory(from: base, byteCount: count)
    }
}

/// Unmarshal a UTF-8 flat string. Builds `String` directly from the wire bytes
/// (no intermediate `Data` allocation).
@inline(__always)
public func unmarshal_string(buffer: UnsafeRawPointer, offset: Int) -> String {
    let dataOffset = Int(buffer.load(fromByteOffset: offset, as: UInt32.self)) + offset
    let count = Int(buffer.load(fromByteOffset: offset + 4, as: UInt32.self))
    guard count > 0 else { return "" }

    let bytes = UnsafeRawBufferPointer(start: buffer.advanced(by: dataOffset), count: count)
    return String(decoding: bytes, as: UTF8.self)
}

// MARK: - Vector Marshalling

/// Marshal a contiguous array of trivial/fundamental elements into a flat vector.
@inline(__always)
public func marshal_fundamental_vector<T>(buffer: FlatBuffer, offset: Int, vector: [T]) {
    let elementSize = MemoryLayout<T>.stride
    let alignment = MemoryLayout<T>.alignment
    let count = vector.count
    let dataOffset = _alloc(
        buffer: buffer, vectorOffset: offset, count: count, elementSize: elementSize, align: alignment)

    guard count > 0 else { return }
    // Fresh pointer after allocation (may have reallocated).
    guard let data = buffer.data else { return }
    vector.withUnsafeBytes { bytes in
        guard let base = bytes.baseAddress else { return }
        data.advanced(by: dataOffset).copyMemory(
            from: base,
            byteCount: count * elementSize
        )
    }
}

/// Unmarshal a flat vector of fundamental elements with a single bulk copy
/// (same path as `unmarshal_fundamental_array`).
@inline(__always)
public func unmarshal_fundamental_vector<T>(buffer: UnsafeRawPointer, offset: Int) -> [T] {
    let dataOffset = Int(buffer.load(fromByteOffset: offset + 0, as: UInt32.self)) + offset
    let count = Int(buffer.load(fromByteOffset: offset + 4, as: UInt32.self))
    guard count > 0 else { return [] }

    let pointer = buffer.advanced(by: dataOffset).assumingMemoryBound(to: T.self)
    return Array(UnsafeBufferPointer(start: pointer, count: count))
}

/// MARK: - String Vector Marshalling (special case of vector of fundamental type)

/// Encodes an array of strings as a `vector<string>` field. Used by generated code.
public func marshal_string_vector(buffer: FlatBuffer, offset: Int, vector: [String]) {
    let dataOffset = _alloc(buffer: buffer, vectorOffset: offset, count: vector.count, elementSize: 8, align: 4)

    if vector.count > 0 {
        for (index, element) in vector.enumerated() {
            marshal_string(buffer: buffer, offset: dataOffset + index * 8, string: element)
        }
    }
}

/// Decodes a `vector<string>` field. Used by generated code.
public func unmarshal_string_vector(buffer: UnsafeRawPointer, offset: Int) -> [String] {
    let dataOffset = Int(buffer.load(fromByteOffset: offset + 0, as: UInt32.self)) + offset
    let count = Int(buffer.load(fromByteOffset: offset + 4, as: UInt32.self))
    guard count > 0 else { return [] }

    var result: [String] = []
    result.reserveCapacity(count)

    for i in 0..<count {
        result.append(
            unmarshal_string(buffer: buffer, offset: dataOffset + i * 8))
    }

    return result
}

/// MARK: - Struct Vector Marshalling (for vectors of non-fundamental types)

/// Encodes an array of messages as a `vector<Message>` field. Used by generated code.
public func marshal_struct_vector<T>(
    buffer: FlatBuffer,
    offset: Int,
    vector: [T],
    elementSize: Int,
    elementAlignment: Int,
    marshalElement: (FlatBuffer, Int, T) -> Void
) {
    let dataOffset = _alloc(buffer: buffer, vectorOffset: offset, count: vector.count, elementSize: elementSize, align: elementAlignment)

    if vector.count > 0 {
        for (index, element) in vector.enumerated() {
            marshalElement(buffer, dataOffset + index * elementSize, element)
        }
    }
}

/// Decodes a `vector<Message>` field. Used by generated code.
public func unmarshal_struct_vector<T>(
    buffer: UnsafeRawPointer,
    offset: Int,
    elementSize: Int,
    unmarshalElement: (UnsafeRawPointer, Int) throws -> T
) rethrows -> [T] {
    let dataOffset = Int(buffer.load(fromByteOffset: offset + 0, as: UInt32.self)) + offset
    let n = buffer.load(fromByteOffset: offset + 4, as: UInt32.self)
    guard n != 0 else { return [] }

    var result: [T] = []
    result.reserveCapacity(Int(n))
    
    for i in 0..<Int(n) {
        let element = try unmarshalElement(buffer, dataOffset + i * elementSize)
        result.append(element)
    }

    return result
}

// MARK: - Array Marshalling

/// Encodes a fixed-size array of plain values (`T[N]`). Used by generated code.
public func marshal_fundamental_array<T>(buffer: FlatBuffer, offset: Int, array: [T], count: Int) {
    guard count > 0, let data = buffer.data else { return }
    array.withUnsafeBytes { bytes in
        data.advanced(by: offset).copyMemory(
            from: bytes.baseAddress!,
            byteCount: count * MemoryLayout<T>.stride
        )
    }
}

/// Decodes a fixed-size array of plain values. Used by generated code.
public func unmarshal_fundamental_array<T>(buffer: UnsafeRawPointer, offset: Int, count: Int) -> [T] {
    let pointer = buffer.advanced(by: offset).assumingMemoryBound(to: T.self)
    return Array(UnsafeBufferPointer(start: pointer, count: count))
}

/// MARK: - String Array Marshalling (special case of array of fundamental type)

/// Encodes a fixed-size array of strings. Used by generated code.
public func marshal_string_array(buffer: FlatBuffer, offset: Int, stringArray: [String], count: Int) {
    for i in 0..<count {
        marshal_string(buffer: buffer, offset: offset + i * 8, string: stringArray[i])
    }
}

/// Decodes a fixed-size array of strings. Used by generated code.
public func unmarshal_string_array(buffer: UnsafeRawPointer, offset: Int, count: Int) -> [String] {
    var result: [String] = []
    result.reserveCapacity(count)

    for i in 0..<count {
        result.append(unmarshal_string(buffer: buffer, offset: offset + i * 8))
    }

    return result
}

/// MARK: - Struct Array Marshalling (for arrays of non-fundamental types)

/// Encodes a fixed-size array of messages. Used by generated code.
public func marshal_struct_array<T>(
    buffer: FlatBuffer,
    offset: Int,
    array: [T],
    count: Int,
    elementSize: Int,
    marshalElement: (FlatBuffer, Int, T) -> Void
) {
    for i in 0..<count {
        marshalElement(buffer, offset + i * elementSize, array[i])
    }
}

/// Decodes a fixed-size array of messages. Used by generated code.
public func unmarshal_struct_array<T>(
    buffer: UnsafeRawPointer,
    offset: Int,
    count: Int,
    elementSize: Int,
    unmarshalElement: (UnsafeRawPointer, Int) throws -> T
) rethrows -> [T] {
    var result: [T] = []
    result.reserveCapacity(count)

    for i in 0..<count {
        let element = try unmarshalElement(buffer, offset + i * elementSize)
        result.append(element)
    }

    return result
}


// MARK: - Optional Marshalling

/// Writes an optional value with the wire size and alignment of its wrapped type.
public func marshal_optional_value<T>(
    buffer: FlatBuffer,
    offset: Int,
    value: T?,
    valueSize: Int,
    valueAlignment: Int,
    marshalValue: (FlatBuffer, Int, T) -> Void
) {
    guard let value else {
        buffer.storeBytes(of: UInt32(0), toByteOffset: offset, as: UInt32.self)
        return
    }
    let dataOffset = _alloc1(buffer: buffer, flatOffset: offset, elementSize: valueSize, align: valueAlignment)
    marshalValue(buffer, dataOffset, value)
}

/// Encodes an optional plain value (`name?: T`) that is present. Used by generated code.
public func marshal_optional_fundamental<T>(buffer: FlatBuffer, offset: Int, value: T) {
    let elementSize = MemoryLayout<T>.stride
    let alignment = MemoryLayout<T>.alignment

    // Allocate space and get absolute offset where value will be stored
    let dataOffset = _alloc1(buffer: buffer, flatOffset: offset, elementSize: elementSize, align: alignment)

    // Write the value at the allocated location - get fresh pointer after allocation
    guard let data = buffer.data else { return }
    data.storeBytes(of: value, toByteOffset: dataOffset, as: T.self)
}

/// Encodes an optional message that is present. Used by generated code.
public func marshal_optional_struct<T>(
    buffer: FlatBuffer,
    offset: Int,
    value: T,
    marshalFunc: (FlatBuffer, Int) -> Void
) {
    // For structs, estimate size - the marshal function will extend if needed
    let dataOffset = _alloc1(buffer: buffer, flatOffset: offset, elementSize: 128, align: 4)

    marshalFunc(buffer, dataOffset)
}

/// Decodes an optional plain value; nil when absent. Used by generated code.
public func unmarshal_optional_fundamental<T>(buffer: UnsafeRawPointer, offset: Int) -> T? {
    // Read the relative offset
    let relativeOffset = buffer.load(fromByteOffset: offset, as: UInt32.self)
    guard relativeOffset != 0 else { return nil }

    // Calculate absolute offset and read value
    let dataOffset = offset + Int(relativeOffset)
    return buffer.load(fromByteOffset: dataOffset, as: T.self)
}

/// Decodes an optional message; nil when absent. Used by generated code.
public func unmarshal_optional_struct<T>(
    buffer: UnsafeRawPointer,
    offset: Int,
    unmarshalFunc: (UnsafeRawPointer, Int) throws -> T
) rethrows -> T? {
    // Read the relative offset
    let relativeOffset = buffer.load(fromByteOffset: offset, as: UInt32.self)
    guard relativeOffset != 0 else { return nil }
    
    // Calculate absolute offset and unmarshal
    let dataOffset = offset + Int(relativeOffset)
    return try unmarshalFunc(buffer, dataOffset)
}


// MARK: - ObjectId Marshalling

let marshal_object_id = detail.marshal_ObjectId

// MARK: - NPRPCObject marshalling

/// Unmarshal a remote object reference from flat buffer
/// This is the Swift equivalent of C++ create_object_from_flat
/// Pass the raw buffer pointer directly to C++ to avoid data duplication
public func unmarshal_object_proxy(buffer: UnsafeRawPointer, offset: Int, endpoint: NPRPCEndpoint) throws -> NPRPCObject {
    // Call the C++ bridge function that handles all the logic
    // It creates a view-mode flat_buffer and ObjectId_Direct on the stack
    var objectHandle: UnsafeMutableRawPointer? = nil
    let result = nprpc_create_object_from_flat(
        UnsafeMutableRawPointer(mutating: buffer),  // Cast away const - C++ won't modify
        UInt32(offset),
        UInt32(endpoint.type.rawValue),
        endpoint.hostname,
        endpoint.port,
        &objectHandle
    )
    
    switch result {
    case 0:
        // Success but null object (invalid_object_id)
        return NPRPCObject()
    case 1:
        // Success with valid object
        guard let handle = objectHandle else {
            throw RuntimeError(message: "Bridge returned success but null handle")
        }
        return NPRPCObject(handle: handle)
    case -3:
        throw RuntimeError(message: "Failed to select endpoint for object, endpoint: \(endpoint.toURL())")
    default:
        throw RuntimeError(message: "Failed to create object from flat buffer, error code: \(result)")
    }
}

// MARK: - Safety Checks for Untrusted Input

/// Check that a struct at the given offset fits within the buffer
/// - Parameters:
///   - bufferSize: Total buffer size in bytes
///   - offset: Offset where struct starts
///   - structSize: Expected size of the struct
/// - Returns: true if valid, false if out of bounds
@inline(__always)
public func check_struct_bounds(bufferSize: Int, offset: Int, structSize: Int) -> Bool {
    offset >= 0 && offset <= bufferSize && structSize >= 0 && structSize <= bufferSize - offset
}

/// Validate the actual address before an aligned Swift load.
@inline(__always)
public func check_alignment(buffer: UnsafeRawPointer, offset: Int, alignment: Int) -> Bool {
    guard offset >= 0, alignment > 0 else { return false }
    return (UInt(bitPattern: buffer) &+ UInt(offset)) % UInt(alignment) == 0
}

/// Check that a vector/string field has valid bounds
/// The first 4 bytes at offset contain the relative data offset (from offset)
/// The next 4 bytes contain the count
/// - Parameters:
///   - buffer: Raw buffer pointer
///   - bufferSize: Total buffer size in bytes  
///   - offset: Offset where vector header starts
///   - elementSize: Size of each element
/// - Returns: true if valid, false if out of bounds
@inline(__always)
public func check_vector_bounds(buffer: UnsafeRawPointer, bufferSize: Int, offset: Int,
                                elementSize: Int, elementAlignment: Int = 1) -> Bool {
    guard check_struct_bounds(bufferSize: bufferSize, offset: offset, structSize: 8),
          check_alignment(buffer: buffer, offset: offset, alignment: 4),
          elementSize > 0 else { return false }
    let relativeOffset = Int(buffer.load(fromByteOffset: offset, as: UInt32.self))
    let count = Int(buffer.load(fromByteOffset: offset + 4, as: UInt32.self))
    guard count > 0 else { return true }
    // Subtract/divide before adding/multiplying, so malformed lengths cannot overflow.
    guard relativeOffset >= 8, relativeOffset <= bufferSize - offset else { return false }
    let dataOffset = offset + relativeOffset
    return check_alignment(buffer: buffer, offset: dataOffset, alignment: elementAlignment)
        && count <= (bufferSize - dataOffset) / elementSize
}

/// Check that a string field has valid bounds
/// Strings are stored like vectors of UInt8
@inline(__always)
public func check_string_bounds(buffer: UnsafeRawPointer, bufferSize: Int, offset: Int) -> Bool {
    return check_vector_bounds(buffer: buffer, bufferSize: bufferSize, offset: offset, elementSize: 1)
}

/// Check that an optional field has valid bounds
/// Optionals have a 4-byte presence flag, followed by the relative data offset
/// - Parameters:
///   - buffer: Raw buffer pointer
///   - bufferSize: Total buffer size in bytes
///   - offset: Offset where optional header starts
///   - valueSize: Size of the optional value (when present)
/// - Returns: true if valid, false if out of bounds
@inline(__always)
public func check_optional_bounds(buffer: UnsafeRawPointer, bufferSize: Int, offset: Int,
                                  valueSize: Int, valueAlignment: Int = 1) -> Bool {
    guard check_struct_bounds(bufferSize: bufferSize, offset: offset, structSize: 4),
          check_alignment(buffer: buffer, offset: offset, alignment: 4) else { return false }
    let relativeOffset = Int(buffer.load(fromByteOffset: offset, as: UInt32.self))
    guard relativeOffset != 0 else { return true }
    guard relativeOffset >= 4, relativeOffset <= bufferSize - offset else { return false }
    let dataOffset = offset + relativeOffset
    return check_struct_bounds(bufferSize: bufferSize, offset: dataOffset, structSize: valueSize)
        && check_alignment(buffer: buffer, offset: dataOffset, alignment: valueAlignment)
}
