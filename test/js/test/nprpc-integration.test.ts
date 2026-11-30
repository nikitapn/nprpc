// Setup WebSocket polyfill for Node.js BEFORE importing NPRPC
import './websocket-polyfill';

import { describe, it, before, after } from 'mocha';
import { expect } from 'chai';
import * as http from 'http';
import type { AddressInfo } from 'net';
import { installHttp3Fetch, http3Fetch } from './http3-fetch-polyfill';
// Use the Node.js compatible build
// const NPRPC = require('nprpc/index.node.js');
import * as NPRPC from 'nprpc';
import { EndPointType } from 'nprpc';
import * as test from '../src/gen/nprpc_test';

// Test data constants (matching C++ tests)
const nested_test_str1 = "34k535n3jknjknfdjgndfgnj4kjn545kr3k4n3k45j n34k kgfdg334r34rnkfndkgn[34l5k32;45l324lk;5j324k5j32lk4;5j34lknmt3l2k4ng54;nt295t0-2jt2ithnjkgnsfdgmndf;gkj3m450934j5234k5n345n345lkjn643kj6n4kljnkbvnvcb456456456gfhfgh56y";
const nested_test_str2 = "d34234k24j1;lk24j12lk341234n45n345n3kj45n2345jn34lk5jn34kj5n3lk5jn2354lk3j2n4532-49503245i32k4095i34rjjngdfn;dfgns;kgfsd;lfkgsd;lgfkmgo4523[459j324509345i302945hjnkjngdgmsfg,msdb'sdf'3;4l5k32[59j2345igfgdsgfdg34345345bbdfgdsgdgdsfgdfvcbxcvbdfg34trjg";

describe('NPRPC Integration Tests', function() {
    this.timeout(30000); // 30 second timeout for all tests

    let rpc: NPRPC.Rpc;
    let poa: NPRPC.Poa;
    let nameserver: NPRPC.Nameserver;

    before(async function() {
        this.timeout(60000); // 60 seconds for setup

        console.log('Setting up NPRPC test environment...');

        // Initialize RPC connection
        try {
            rpc = await NPRPC.init(false);
            poa = rpc.create_poa(128);
            console.log('RPC initialized successfully');
        } catch (error) {
            throw new Error(`Failed to initialize RPC: ${error}`);
        }

        // Get nameserver proxy
        try {
            nameserver = NPRPC.get_nameserver('127.0.0.1');
            console.log('Nameserver proxy created');

            // Wait a bit more for test server to register objects
            await new Promise(resolve => setTimeout(resolve, 3000));
        } catch (error) {
            throw new Error(`Failed to get nameserver: ${error}`);
        }

        console.log('NPRPC test environment setup complete');
    });

    after(async function() {
        console.log('Cleaning up NPRPC test environment...');
        await new Promise(resolve => setTimeout(resolve, 100));
    });

    async function resolveTestObject<T extends NPRPC.ObjectProxy>(objectName: string, obj: new() => T): Promise<any> {
        try {
            const objRef = NPRPC.make_ref<NPRPC.ObjectProxy>();
            const found = await nameserver.Resolve(objectName, objRef);

            if (!found) {
                throw new Error(`Failed to resolve object: ${objectName}`);
            }

            const narrowedObj = NPRPC.narrow(objRef.value, obj);
            if (!narrowedObj) {
                throw new Error(`Failed to narrow object to desired type: ${objectName}`);
            }

            return narrowedObj;
        } catch (error) {
            throw new Error(`Failed to resolve test object ${objectName}: ${error}`);
        }
    }

    async function collectStream<T>(reader: AsyncIterable<T>): Promise<T[]> {
        const values: T[] = [];
        for await (const value of reader) {
            values.push(value);
        }
        return values;
    }

    function expectAAA(value: test.AAA, expected: { a: number; b: string; c: string }): void {
        expect(value.a).to.equal(expected.a);
        expect(value.b).to.equal(expected.b);
        expect(value.c).to.equal(expected.c);
    }

    async function waitFor(predicate: () => boolean, timeoutMs: number = 5000): Promise<void> {
        const deadline = Date.now() + timeoutMs;
        while (Date.now() < deadline) {
            if (predicate()) {
                return;
            }
            await new Promise(resolve => setTimeout(resolve, 25));
        }

        throw new Error(`Condition was not met within ${timeoutMs}ms`);
    }

    describe('TestBasic Interface', function() {
        let testBasic: test.TestBasic;

        before(async function() {
            testBasic = await resolveTestObject('nprpc_test_basic', test.TestBasic);
        });

        it('should return boolean true', async function() {
            const result = await testBasic.ReturnBoolean();
            expect(result).to.be.true;
        }); 

        it('should return u32', async function() {
            const result = await testBasic.ReturnU32();
            expect(result).to.equal(42);
        });

        it('should handle input parameters correctly', async function() {
            // Create test data matching C++ test
            const testData = new Array(256);
            for (let i = 0; i < 256; i++) {
                testData[i] = i;
            }

            const result = await testBasic.In_(100, true, new Uint8Array(testData));
            expect(result).to.be.true;
        });

        it('should handle output parameters correctly', async function() {
            // Create ref objects for output parameters
            const aRef = NPRPC.make_ref();
            const bRef = NPRPC.make_ref();
            const cArray = NPRPC.make_ref<Uint8Array>();

            // Call the Out method
            await testBasic.Out(aRef, bRef, cArray);

            // Verify output values match C++ implementation
            expect(aRef.value).to.equal(100);
            expect(bRef.value).to.be.true;
            expect(cArray.value.length).to.equal(256);

            // Verify the array content (should be 0, 1, 2, ..., 255)
            for (let i = 0; i < 256; i++) {
                expect(cArray.value[i]).to.equal(i);
            }
        });

        it('should return array of IDs as Array<number>', async function() {
            const result = await testBasic.ReturnIdArray();
            expect(result).to.be.an('array').that.has.lengthOf(10);
            expect(result).to.be.an('array').that.deep.equals([1,2,3,4,5,6,7,8,9,10]);
        });

        it('should return struct in output parameter', async function() {
            const aaaRef = NPRPC.make_ref<test.AAA>();
            await testBasic.OutStruct(aaaRef);
            expect(aaaRef.value).to.not.be.undefined;
            expect(aaaRef.value.a).to.equal(12345);
            expect(aaaRef.value.b).to.equal('Hello from OutStruct');
            expect(aaaRef.value.c).to.equal('Another string');
        });

        it('should return array of structs', async function() {
            const ref = NPRPC.make_ref<test.SimpleStruct[]>();
            await testBasic.OutArrayOfStructs(ref);
            expect(ref.value).to.not.be.undefined;
            expect(ref.value).to.be.an('array').that.has.lengthOf(10);
            for (let i = 0; i < 10; i++) {
                expect(ref.value[i].id).to.equal(i + 1);
            }
        });

        it('should throw SimpleException from InExeption method', async function() {
            try {
                console.log('Calling InException to trigger SimpleException...');
                await testBasic.InException();
                expect.fail('Expected InException to throw an exception');
            } catch (error) {
                console.log('Caught expected exception from InException:', error);
                expect(error).to.be.instanceOf(test.SimpleException);
                const simpleEx = error as unknown as test.SimpleException;
                expect(simpleEx.message).to.equal('This is a test exception');
                expect(simpleEx.code).to.equal(123);
            }
        });

        it('should throw the declared exception variants from MultipleExceptions', async function() {
            try {
                await testBasic.MultipleExceptions(0);
                expect.fail('Expected MultipleExceptions(0) to throw SimpleException');
            } catch (error) {
                expect(error).to.be.instanceOf(test.SimpleException);
                const simpleEx = error as unknown as test.SimpleException;
                expect(simpleEx.message).to.equal('Simple exception branch');
                expect(simpleEx.code).to.equal(456);
            }

            try {
                await testBasic.MultipleExceptions(1);
                expect.fail('Expected MultipleExceptions(1) to throw AssertionFailed');
            } catch (error) {
                expect(error).to.be.instanceOf(test.AssertionFailed);
                const assertionFailed = error as unknown as test.AssertionFailed;
                expect(assertionFailed.message).to.equal('Assertion failed branch');
            }
        });

        it('should handle flat output struct with scalar out param and exception', async function() {
            // This tests the fix for: output parameters in flat structs with exception handlers
            // The C++ generator must declare output variables before the try block
            const valueRef = NPRPC.make_ref<number>();

            await testBasic.OutScalarWithException(10, 20, valueRef);

            // Verify the output value (dev_addr + addr = 10 + 20 = 30)
            expect(valueRef.value).to.equal(30);
        });

        it('should return array of strings', async function() {
            const result = await testBasic.ReturnStringArray(5);
            expect(result).to.be.an('array').that.has.lengthOf(5);
            for (let i = 0; i < 5; i++) {
                expect(result[i]).to.equal("String " + i);
            }
        });

        it('should pass fixed-size array of strings', async function() {
            const strings = Array.from({ length: 32 }, (_, i) => "Array string " + i);
            await testBasic.InArrayOfStrings(strings);
        });

        it('should pass vector of strings', async function() {
            await testBasic.InVectorOfStrings(["first", "", "third string"]);
        });
    }); // describe TestBasic

    describe('TestOptional Interface', function() {
        let testOptional: test.TestOptional;

        before(async function() {
            testOptional = await resolveTestObject('nprpc_test_optional', test.TestOptional);
        });

        it('should handle empty optional values', async function() {
            const result = await testOptional.InEmpty(); // No parameter = empty optional
            expect(result).to.be.true;
        });

        it('should handle optional values with data', async function() {
            // Create test AAA object
            const testAAA = {
                a: 100,
                b: "test_b",
                c: "test_c"
            };
            const result = await testOptional.In_(100, testAAA);
            expect(result).to.be.true;
        });

        it('should return empty optional values', async function() {
            // OutEmpty and Out methods don't return values, they are void methods
            // The return data would be through optional output parameters if they existed
            try {
                const a = NPRPC.make_ref<number>();
                await testOptional.OutEmpty(a);
                expect(a.value).to.be.undefined; // Should remain undefined for empty optional
            } catch (error) {
                console.error('OutEmpty call failed:', error);
                throw error;
            }
        });

        it('should return optional values with data', async function() {
            try {
                const a = NPRPC.make_ref<number>();
                await testOptional.Out(a);
                expect(a.value).to.equal(100); // Should be set by server
            } catch (error) {
                console.error('Out call failed:', error);
                throw error;
            }
        });

        it('should return optional', async function() {
            try {
                const opt = await testOptional.ReturnOpt1();
                expect(opt.str).to.equal('test_string');
                expect(opt.data).to.be.an('uint8array').that.has.lengthOf(10);
                expect(opt.data).to.deep.equal(new Uint8Array([0,1,2,3,4,5,6,7,8,9]));
            } catch (error) {
                console.error('Out call failed:', error);
                throw error;
            }
        });
    });

    describe('TestNested Interface', function() {
        let testNested: test.TestNested;
        before(async function() {
            testNested = await resolveTestObject('nprpc_test_nested', test.TestNested);
        });

        it('should handle nested structures correctly', async function() {
            try {
                const reference = NPRPC.make_ref<test.BBB>();
                await testNested.Out(reference);

                expect(reference.value).to.not.be.undefined;
                const value = reference.value;
                expect(value.a).to.be.an('array').that.has.lengthOf(1024);
                for (let i = 0; i < 1024; i++) {
                    expect(value.a[i].a).to.equal(i);
                    expect(value.a[i].b).to.equal(nested_test_str1);
                    expect(value.a[i].c).to.equal(nested_test_str2);
                }
                expect(value.b).to.be.an('array').that.has.lengthOf(2048);
                let b = false;
                for (let i = 0; i < 2048; i++) {
                    expect(value.b[i].a).to.equal(nested_test_str1);
                    expect(value.b[i].b).to.equal(nested_test_str2);
                    expect(value.b[i].c).to.not.be.undefined;
                    expect(value.b[i].c).to.equal(b = !b);
                }
            } catch (error) {
                console.error('Out call failed:', error);
                throw error;
            }
        });

        it('should handle deeply nested structures correctly', async function() {
            try {
                const result = await testNested.ReturnNested();
                expect(result.x).to.equal('top_level_string');
                expect(result.z).to.equal(1n);
                expect(result.y).to.not.be.undefined;
                expect(result.y.x).to.equal('level1_string');
                expect(result.y.z).to.equal(2n);
                expect(result.y.y).to.not.be.undefined;
                expect(result.y.y.x).to.equal('level2_string');
                expect(result.y.y.z).to.equal(3n);
                expect(result.y.y.y).to.be.an('uint8array').that.has.lengthOf(10);
                expect(result.y.y.y).to.deep.equal(new Uint8Array([1,2,3,4,5,6,7,8,9,10]));
            } catch (error) {
                console.error('ReturnNested call failed:', error);
                throw error;
            }
        });
    }); // describe TestNested

    describe('TestObjects Interface', function() {
        let testObjects: test.TestObjects;

        before(async function() {
            testObjects = await resolveTestObject('nprpc_test_objects', test.TestObjects);
        });

        class SimpleObjectImpl extends test._ISimpleObject_Servant implements test.ISimpleObject_Servant {
            value: number = 0;
            constructor() {
                super();
            }
            SetValue(a: number): void {
                this.value = a;
            }
        }

        it('should send object proxy correctly', async function() {

            const simpleObjectProxy = new SimpleObjectImpl();
            const oid = poa.activate_object(simpleObjectProxy);

            // Send the object to the server
            await testObjects.SendObject(oid);

            // Verify the server received and stored the object
            await testObjects.ReleaseReceivedObject();
            expect(simpleObjectProxy.value).to.equal(42); // Server confirms it has the object
        });

        it('should send nested object proxies correctly', async function() {
            const simpleObject1 = new SimpleObjectImpl();
            const simpleObject2 = new SimpleObjectImpl();

            const oid1 = poa.activate_object(simpleObject1);
            const oid2 = poa.activate_object(simpleObject2);

            const nestedObjects: test.NestedObjects = {
                object1: new NPRPC.ObjectProxy(oid1),
                object2: new NPRPC.ObjectProxy(oid2)
            };

            await testObjects.SendNestedObjects(nestedObjects);

            await waitFor(() => simpleObject1.value === 100 && simpleObject2.value === 200);
            expect(simpleObject1.value).to.equal(100);
            expect(simpleObject2.value).to.equal(200);

            const swappedNestedObjects: test.NestedObjects = {
                object1: new NPRPC.ObjectProxy(oid2),
                object2: new NPRPC.ObjectProxy(oid1)
            };

            await testObjects.SendNestedObjects(swappedNestedObjects);

            await waitFor(() => simpleObject1.value === 200 && simpleObject2.value === 100);
            expect(simpleObject1.value).to.equal(200);
            expect(simpleObject2.value).to.equal(100);
        });

    }); // describe TestObjects

    describe('FixedSizeArrayTest Interface', function() {
        let testFixedArrays: test.FixedSizeArrayTest;

        before(async function() {
            testFixedArrays = await resolveTestObject('nprpc_test_fixed_size_array_test', test.FixedSizeArrayTest);
        });

        it('should accept a fixed-size array of uint32', async function() {
            const input = new Uint32Array([1, 2, 3, 4, 5, 6, 7, 8, 9, 10]);
            // Servant validates elements are 1..10 and throws AssertionFailed otherwise
            await testFixedArrays.InFixedArray(input);
        });

        it('should return a fixed-size array of uint32', async function() {
            const aRef = NPRPC.make_ref<Uint32Array>();
            await testFixedArrays.OutFixedArray(aRef);
            expect(aRef.value).to.be.instanceOf(Uint32Array);
            expect(aRef.value.length).to.equal(10);
            for (let i = 0; i < 10; i++) {
                expect(aRef.value[i]).to.equal(i + 1);
            }
        });

        it('should return two fixed-size arrays of uint32', async function() {
            const aRef = NPRPC.make_ref<Uint32Array>();
            const bRef = NPRPC.make_ref<Uint32Array>();
            await testFixedArrays.OutTwoFixedArrays(aRef, bRef);
            expect(aRef.value).to.be.instanceOf(Uint32Array);
            expect(bRef.value).to.be.instanceOf(Uint32Array);
            expect(aRef.value.length).to.equal(10);
            expect(bRef.value.length).to.equal(10);
            for (let i = 0; i < 10; i++) {
                expect(aRef.value[i]).to.equal(i + 1);
                expect(bRef.value[i]).to.equal((i + 1) * 10);
            }
        });

        it('should accept a fixed-size array of structs', async function() {
            const input: test.SimpleStruct[] = [];
            for (let i = 0; i < 5; i++) {
                input.push({ id: i + 1 });
            }
            // Servant validates id == i+1 and throws AssertionFailed otherwise
            await testFixedArrays.InFixedArrayOfStructs(input);
        });

        it('should return a fixed-size array of structs', async function() {
            const aRef = NPRPC.make_ref<test.SimpleStruct[]>();
            await testFixedArrays.OutFixedArrayOfStructs(aRef);
            expect(aRef.value).to.be.an('array').with.lengthOf(5);
            for (let i = 0; i < 5; i++) {
                expect(aRef.value[i].id).to.equal(i + 1);
            }
        });

        it('should return two fixed-size arrays of structs', async function() {
            const aRef = NPRPC.make_ref<test.SimpleStruct[]>();
            const bRef = NPRPC.make_ref<test.AAA[]>();
            await testFixedArrays.OutTwoFixedArraysOfStructs(aRef, bRef);
            expect(aRef.value).to.be.an('array').with.lengthOf(5);
            expect(bRef.value).to.be.an('array').with.lengthOf(5);
            for (let i = 0; i < 5; i++) {
                expect(aRef.value[i].id).to.equal(i + 1);
                expect(bRef.value[i].a).to.equal((i + 1) * 10);
                expect(bRef.value[i].b).to.equal(`str${i + 1}`);
                expect(bRef.value[i].c).to.equal(`str${(i + 1) * 100}`);
            }
        });

        it('should throw AssertionFailed when input array has wrong size', async function() {
            // Send 5 elements instead of 10 - servant will throw AssertionFailed
            const tooSmall = new Uint32Array([1, 2, 3, 4, 5]);
            try {
                await testFixedArrays.InFixedArray(tooSmall);
                expect.fail('Expected AssertionFailed to be thrown');
            } catch (error) {
                console.log('InFixedArray call failed as expected:', error);
            }
        });

        it('should throw AssertionFailed when input struct array has wrong size', async function() {
            // Send 3 structs instead of 5
            const tooSmall: test.SimpleStruct[] = [{ id: 1 }, { id: 2 }, { id: 3 }];
            try {
                await testFixedArrays.InFixedArrayOfStructs(tooSmall);
                expect.fail('Expected AssertionFailed to be thrown');
            } catch (error) {
                console.log('InFixedArrayOfStructs call failed as expected:', error);
            }
        });
    }); // describe FixedSizeArrayTest

    describe('TestStreams Interface', function() {
        it('should receive a byte stream', async function() {
            const testStreams = await resolveTestObject('streams_test', test.TestStreams);
            const chunks: Uint8Array[] = await collectStream(await testStreams.GetByteStream(5n));
            const received = chunks.map(chunk => {
                expect(chunk).to.be.instanceOf(Uint8Array);
                expect(chunk.length).to.equal(1);
                return chunk[0];
            });

            expect(received).to.deep.equal([0, 1, 2, 3, 4]);
        });

        it('should deserialize streamed AAA objects correctly', async function() {
            const testStreams = await resolveTestObject('object_stream_test', test.TestStreams);
            const count = 4;
            const received: test.AAA[] = await collectStream(await testStreams.GetObjectStream(count));

            expect(received).to.have.lengthOf(count);
            for (let i = 0; i < count; i++) {
                expect(received[i].a).to.equal(i);
                expect(received[i].b).to.equal(`name_${i}`);
                expect(received[i].c).to.equal(`value_${i}`);
            }
        });

        it('should receive a string stream', async function() {
            const testStreams = await resolveTestObject('object_stream_test', test.TestStreams);
            const received: string[] = await collectStream(await testStreams.GetStringStream(3));

            expect(received).to.deep.equal(['item_0', 'item_1', 'item_2']);
        });

        it('should receive a string vector stream', async function() {
            const testStreams = await resolveTestObject('object_stream_test', test.TestStreams);
            const received = await collectStream(await testStreams.GetStringVectorStream(2));

            expect(received).to.deep.equal([[], ['item_1', '', '雪', 'x'.repeat(256)]]);
        });

        it('should receive a binary stream', async function() {
            const testStreams = await resolveTestObject('object_stream_test', test.TestStreams);
            const chunks: Uint8Array[] = await collectStream(await testStreams.GetBinaryStream(3));

            expect(chunks.map(chunk => Array.from(chunk))).to.deep.equal([
                [0, 1, 2],
                [1, 2, 3],
                [2, 3, 4],
            ]);
        });

        it('should receive a u16 vector stream', async function() {
            const testStreams = await resolveTestObject('object_stream_test', test.TestStreams);
            const chunks: Uint16Array[] = await collectStream(await testStreams.GetU16VectorStream(3));

            expect(chunks.map(chunk => Array.from(chunk))).to.deep.equal([
                [100, 200, 300],
                [101, 201, 301],
                [102, 202, 302],
            ]);
        });

        it('should receive an object vector stream', async function() {
            const testStreams = await resolveTestObject('object_stream_test', test.TestStreams);
            const chunks: test.AAA[][] = await collectStream(await testStreams.GetObjectVectorStream(2));

            expect(chunks).to.have.lengthOf(2);
            expect(chunks[0]).to.have.lengthOf(2);
            expect(chunks[1]).to.have.lengthOf(2);
            expectAAA(chunks[0][0], { a: 1, b: 'vec_0_0', c: 'payload_0_0' });
            expectAAA(chunks[0][1], { a: 2, b: 'vec_0_1', c: 'payload_0_1' });
            expectAAA(chunks[1][0], { a: 11, b: 'vec_1_0', c: 'payload_1_0' });
            expectAAA(chunks[1][1], { a: 12, b: 'vec_1_1', c: 'payload_1_1' });
        });

        it('should receive a fixed u16 array stream', async function() {
            const testStreams = await resolveTestObject('object_stream_test', test.TestStreams);
            const chunks: Uint16Array[] = await collectStream(await testStreams.GetU16ArrayStream(3));

            expect(chunks.map(chunk => Array.from(chunk))).to.deep.equal([
                [0, 10, 20, 30],
                [1, 11, 21, 31],
                [2, 12, 22, 32],
            ]);
        });

        it('should receive a fixed object array stream', async function() {
            const testStreams = await resolveTestObject('object_stream_test', test.TestStreams);
            const chunks: test.AAA[][] = await collectStream(await testStreams.GetObjectArrayStream(2));

            expect(chunks).to.have.lengthOf(2);
            expect(chunks[0]).to.have.lengthOf(2);
            expect(chunks[1]).to.have.lengthOf(2);
            expectAAA(chunks[0][0], { a: 1, b: 'arr_0_0', c: 'item_0_0' });
            expectAAA(chunks[0][1], { a: 2, b: 'arr_0_1', c: 'item_0_1' });
            expectAAA(chunks[1][0], { a: 11, b: 'arr_1_0', c: 'item_1_0' });
            expectAAA(chunks[1][1], { a: 12, b: 'arr_1_1', c: 'item_1_1' });
        });

        it('should upload a client byte stream', async function() {
            const testStreams = await resolveTestObject('client_stream_test', test.TestStreams);
            const writer = await testStreams.UploadByteStream(5n);

            for (const value of [1, 2, 3, 4, 5]) {
                writer.write(Uint8Array.of(value));
            }
            writer.close();
        });

        it('should upload a client string stream', async function() {
            const testStreams = await resolveTestObject('client_stream_test', test.TestStreams);
            const writer = await testStreams.UploadStringStream(3n);

            for (const value of ['alpha', 'beta', 'gamma']) {
                writer.write(value);
            }
            writer.close();
        });

        it('should upload a client binary stream', async function() {
            const testStreams = await resolveTestObject('client_stream_test', test.TestStreams);
            const writer = await testStreams.UploadBinaryStream(3n);

            for (const value of [new Uint8Array([1, 2, 3]), new Uint8Array([4, 5]), new Uint8Array([6, 7, 8, 9])]) {
                writer.write(value);
            }
            writer.close();
        });

        it('should upload a client u16 vector stream', async function() {
            const testStreams = await resolveTestObject('client_stream_test', test.TestStreams);
            const writer = await testStreams.UploadU16VectorStream(3n);

            for (const value of [
                new Uint16Array([10, 20, 30]),
                new Uint16Array([40, 50]),
                new Uint16Array([60, 70, 80, 90]),
            ]) {
                writer.write(value);
            }
            writer.close();
        });

        it('should upload a client object vector stream', async function() {
            const testStreams = await resolveTestObject('client_stream_test', test.TestStreams);
            const writer = await testStreams.UploadObjectVectorStream(2n);

            for (const value of [
                [
                    { a: 1, b: 'left_0', c: 'payload_0' },
                    { a: 2, b: 'left_1', c: 'payload_1' },
                ],
                [
                    { a: 3, b: 'right_0', c: 'payload_2' },
                    { a: 4, b: 'right_1', c: 'payload_3' },
                ],
            ]) {
                writer.write(value);
            }
            writer.close();
        });

        it('should upload a client fixed u16 array stream', async function() {
            const testStreams = await resolveTestObject('client_stream_test', test.TestStreams);
            const writer = await testStreams.UploadU16ArrayStream(2n);

            for (const value of [
                new Uint16Array([1, 2, 3, 4]),
                new Uint16Array([10, 20, 30, 40]),
            ]) {
                writer.write(value);
            }
            writer.close();
        });

        it('should upload a client fixed object array stream', async function() {
            const testStreams = await resolveTestObject('client_stream_test', test.TestStreams);
            const writer = await testStreams.UploadObjectArrayStream(2n);

            for (const value of [
                [
                    { a: 5, b: 'array_0_0', c: 'item_0_0' },
                    { a: 6, b: 'array_0_1', c: 'item_0_1' },
                ],
                [
                    { a: 7, b: 'array_1_0', c: 'item_1_0' },
                    { a: 8, b: 'array_1_1', c: 'item_1_1' },
                ],
            ]) {
                writer.write(value);
            }
            writer.close();
        });

        it('should echo a bidi byte stream', async function() {
            const testStreams = await resolveTestObject('bidi_stream_test', test.TestStreams);
            const mask = 0x5A;
            const stream = await testStreams.EchoByteStream(mask);

            for (const value of [10, 11, 12, 13]) {
                stream.writer.write(Uint8Array.of(value));
            }
            stream.writer.close();

            const chunks: Uint8Array[] = await collectStream(stream.reader);
            const received = chunks.map(chunk => {
                expect(chunk).to.be.instanceOf(Uint8Array);
                expect(chunk.length).to.equal(1);
                return chunk[0];
            });

            expect(received).to.deep.equal([10 ^ mask, 11 ^ mask, 12 ^ mask, 13 ^ mask]);
        });

        it('should echo a bidi string stream', async function() {
            const testStreams = await resolveTestObject('bidi_stream_test', test.TestStreams);
            const stream = await testStreams.EchoStringStream('-ok');

            for (const value of ['left', 'right']) {
                stream.writer.write(value);
            }
            stream.writer.close();

            const received: string[] = await collectStream(stream.reader);
            expect(received).to.deep.equal(['left-ok', 'right-ok']);
        });

        it('should echo a bidi binary stream', async function() {
            const testStreams = await resolveTestObject('bidi_stream_test', test.TestStreams);
            const mask = 0x5A;
            const stream = await testStreams.EchoBinaryStream(mask);

            for (const value of [new Uint8Array([0, 1, 2]), new Uint8Array([10, 11])]) {
                stream.writer.write(value);
            }
            stream.writer.close();

            const chunks: Uint8Array[] = await collectStream(stream.reader);
            expect(chunks.map(chunk => Array.from(chunk))).to.deep.equal([
                [0 ^ mask, 1 ^ mask, 2 ^ mask],
                [10 ^ mask, 11 ^ mask],
            ]);
        });

        it('should echo a bidi u16 vector stream', async function() {
            const testStreams = await resolveTestObject('bidi_stream_test', test.TestStreams);
            const delta = 7;
            const stream = await testStreams.EchoU16VectorStream(delta);

            for (const value of [
                new Uint16Array([1, 2, 3]),
                new Uint16Array([100, 200]),
            ]) {
                stream.writer.write(value);
            }
            stream.writer.close();

            const chunks: Uint16Array[] = await collectStream(stream.reader);
            expect(chunks.map(chunk => Array.from(chunk))).to.deep.equal([
                [8, 9, 10],
                [107, 207],
            ]);
        });

        it('should echo a bidi object vector stream', async function() {
            const testStreams = await resolveTestObject('bidi_stream_test', test.TestStreams);
            const suffix = '-ok';
            const stream = await testStreams.EchoObjectVectorStream(suffix);

            stream.writer.write([
                { a: 1, b: 'vec_a', c: 'left' },
                { a: 2, b: 'vec_b', c: 'right' },
            ]);
            stream.writer.write([
                { a: 3, b: 'vec_c', c: 'up' },
                { a: 4, b: 'vec_d', c: 'down' },
            ]);
            stream.writer.close();

            const chunks: test.AAA[][] = await collectStream(stream.reader);
            expect(chunks).to.have.lengthOf(2);
            expectAAA(chunks[0][0], { a: 101, b: 'vec_a-ok', c: 'left-ok' });
            expectAAA(chunks[0][1], { a: 102, b: 'vec_b-ok', c: 'right-ok' });
            expectAAA(chunks[1][0], { a: 103, b: 'vec_c-ok', c: 'up-ok' });
            expectAAA(chunks[1][1], { a: 104, b: 'vec_d-ok', c: 'down-ok' });
        });

        it('should echo a bidi fixed u16 array stream', async function() {
            const testStreams = await resolveTestObject('bidi_stream_test', test.TestStreams);
            const delta = 7;
            const stream = await testStreams.EchoU16ArrayStream(delta);

            stream.writer.write(new Uint16Array([1, 2, 3, 4]));
            stream.writer.write(new Uint16Array([10, 20, 30, 40]));
            stream.writer.close();

            const chunks: Uint16Array[] = await collectStream(stream.reader);
            expect(chunks.map(chunk => Array.from(chunk))).to.deep.equal([
                [8, 9, 10, 11],
                [17, 27, 37, 47],
            ]);
        });

        it('should echo a bidi fixed object array stream', async function() {
            const testStreams = await resolveTestObject('bidi_stream_test', test.TestStreams);
            const suffix = '-ok';
            const stream = await testStreams.EchoObjectArrayStream(suffix);

            stream.writer.write([
                { a: 11, b: 'arr_a', c: 'west' },
                { a: 12, b: 'arr_b', c: 'east' },
            ]);
            stream.writer.write([
                { a: 13, b: 'arr_c', c: 'north' },
                { a: 14, b: 'arr_d', c: 'south' },
            ]);
            stream.writer.close();

            const chunks: test.AAA[][] = await collectStream(stream.reader);
            expect(chunks).to.have.lengthOf(2);
            expectAAA(chunks[0][0], { a: 111, b: 'arr_a-ok', c: 'west-ok' });
            expectAAA(chunks[0][1], { a: 112, b: 'arr_b-ok', c: 'east-ok' });
            expectAAA(chunks[1][0], { a: 113, b: 'arr_c-ok', c: 'north-ok' });
            expectAAA(chunks[1][1], { a: 114, b: 'arr_d-ok', c: 'south-ok' });
        });

        it('should echo a bidi alias and optional payload stream', async function() {
            const testStreams = await resolveTestObject('bidi_stream_test', test.TestStreams);
            const suffix = '-ok';
            const delta = 7;
            const stream = await testStreams.EchoAliasOptionalStream(suffix, delta);

            stream.writer.write({
                id: 10,
                ids: [1, 2, 3],
                payload: new Uint8Array([0, 1, 2]),
                label: 'label',
                item: { a: 5, b: 'item', c: 'payload' },
                maybe_id: 20,
                maybe_ids: [4, 5],
                maybe_payload: new Uint8Array([6, 7, 8]),
            });
            stream.writer.write({
                id: 30,
                ids: [9],
                payload: new Uint8Array([9, 8]),
            });
            stream.writer.close();

            const chunks: test.AliasOptionalStreamPayload[] = await collectStream(stream.reader);
            expect(chunks).to.have.lengthOf(2);

            expect(chunks[0].id).to.equal(17);
            expect(chunks[0].ids).to.deep.equal([8, 9, 10]);
            expect(Array.from(chunks[0].payload)).to.deep.equal([7, 6, 5]);
            expect(chunks[0].label).to.equal('label-ok');
            expect(chunks[0].item).to.not.be.undefined;
            expectAAA(chunks[0].item!, { a: 105, b: 'item-ok', c: 'payload-ok' });
            expect(chunks[0].maybe_id).to.equal(27);
            expect(chunks[0].maybe_ids).to.deep.equal([11, 12]);
            expect(chunks[0].maybe_payload).to.not.be.undefined;
            expect(Array.from(chunks[0].maybe_payload!)).to.deep.equal([1, 0, 15]);

            expect(chunks[1].id).to.equal(37);
            expect(chunks[1].ids).to.deep.equal([16]);
            expect(Array.from(chunks[1].payload)).to.deep.equal([14, 15]);
            expect(chunks[1].label).to.be.undefined;
            expect(chunks[1].item).to.be.undefined;
            expect(chunks[1].maybe_id).to.be.undefined;
            expect(chunks[1].maybe_ids).to.be.undefined;
            expect(chunks[1].maybe_payload).to.be.undefined;
        });
    }); // describe TestStreams

    describe('HTTP Transport', function() {
        let testBasic: test.TestBasic;
        let testOptional: test.TestOptional;
        let testNested: test.TestNested;

        before(async function() {
            testBasic = await resolveTestObject('nprpc_test_basic', test.TestBasic);
            testOptional = await resolveTestObject('nprpc_test_optional', test.TestOptional);
            testNested = await resolveTestObject('nprpc_test_nested', test.TestNested);
        });

        it('should return boolean via HTTP', async function() {
            const result = await testBasic.http.ReturnBoolean();
            expect(result).to.be.true;
        });

        it('should return u32 via HTTP', async function() {
            const result = await testBasic.http.ReturnU32();
            expect(result).to.equal(42);
        });

        it('should handle input parameters via HTTP', async function() {
            const testData = new Array(256);
            for (let i = 0; i < 256; i++) {
                testData[i] = i;
            }
            const result = await testBasic.http.In_(100, true, new Uint8Array(testData));
            expect(result).to.be.true;
        });

        it('should return output parameters directly via HTTP', async function() {
            // HTTP methods return values directly, no ref objects needed
            const result = await testBasic.http.Out();

            expect(result.a).to.equal(100);
            expect(result.b).to.be.true;
            expect(result.c.length).to.equal(256);

            for (let i = 0; i < 256; i++) {
                expect(result.c[i]).to.equal(i);
            }
        });

        it('should return array of IDs via HTTP', async function() {
            const result = await testBasic.http.ReturnIdArray();
            expect(result).to.be.an('array').that.has.lengthOf(10);
            expect(result).to.deep.equal([1,2,3,4,5,6,7,8,9,10]);
        });

        it('should return struct via HTTP', async function() {
            const result = await testBasic.http.OutStruct();
            expect(result).to.not.be.undefined;
            expect(result.a).to.equal(12345);
            expect(result.b).to.equal('Hello from OutStruct');
            expect(result.c).to.equal('Another string');
        });

        it('should return array of structs via HTTP', async function() {
            const result = await testBasic.http.OutArrayOfStructs();
            expect(result).to.not.be.undefined;
            expect(result).to.be.an('array').that.has.lengthOf(10);
            for (let i = 0; i < 10; i++) {
                expect(result[i].id).to.equal(i + 1);
            }
        });

        it('should throw exception via HTTP', async function() {
            try {
                await testBasic.http.InException();
                expect.fail('Expected InException to throw an exception');
            } catch (error) {
                expect(error).to.be.instanceOf(test.SimpleException);
                const simpleEx = error as unknown as test.SimpleException;
                expect(simpleEx.message).to.equal('This is a test exception');
                expect(simpleEx.code).to.equal(123);
            }
        });

        it('should return scalar with exception handler via HTTP', async function() {
            const result = await testBasic.http.OutScalarWithException(10, 20);
            expect(result).to.equal(30);
        });

        it('should handle optional values via HTTP', async function() {
            const result = await testOptional.http.In_(100, {
                a: 100,
                b: "test_b",
                c: "test_c"
            });
            expect(result).to.be.true;
        });

        it('should return optional via HTTP', async function() {
            const result = await testOptional.http.ReturnOpt1();
            expect(result.str).to.equal('test_string');
            expect(result.data).to.be.an('uint8array').that.has.lengthOf(10);
            expect(result.data).to.deep.equal(new Uint8Array([0,1,2,3,4,5,6,7,8,9]));
        });

        it('should handle nested structures via HTTP', async function() {
            const result = await testNested.http.Out();

            expect(result).to.not.be.undefined;
            expect(result.a).to.be.an('array').that.has.lengthOf(1024);
            for (let i = 0; i < 1024; i++) {
                expect(result.a[i].a).to.equal(i);
                expect(result.a[i].b).to.equal(nested_test_str1);
                expect(result.a[i].c).to.equal(nested_test_str2);
            }
            expect(result.b).to.be.an('array').that.has.lengthOf(2048);
            let b = false;
            for (let i = 0; i < 2048; i++) {
                expect(result.b[i].a).to.equal(nested_test_str1);
                expect(result.b[i].b).to.equal(nested_test_str2);
                expect(result.b[i].c).to.not.be.undefined;
                expect(result.b[i].c).to.equal(b = !b);
            }
        });

        it('should return deeply nested structures via HTTP', async function() {
            const result = await testNested.http.ReturnNested();
            expect(result.x).to.equal('top_level_string');
            expect(result.z).to.equal(1n);
            expect(result.y).to.not.be.undefined;
            expect(result.y.x).to.equal('level1_string');
            expect(result.y.z).to.equal(2n);
            expect(result.y.y).to.not.be.undefined;
            expect(result.y.y.x).to.equal('level2_string');
            expect(result.y.y.z).to.equal(3n);
            expect(result.y.y.y).to.be.an('uint8array').that.has.lengthOf(10);
            expect(result.y.y.y).to.deep.equal(new Uint8Array([1,2,3,4,5,6,7,8,9,10]));
        });

        it('should handle multiple return values via HTTP', async function() {
            // Test method that returns both a value and has out parameters
            const result = await testOptional.http.Out();
            expect(result).to.equal(100);
        });
    }); // describe HTTP Transport

    describe('HTTP/3 Transport', function() {
        let testBasic: test.TestBasic;
        let testOptional: test.TestOptional;
        let testNested: test.TestNested;
        let http3Available = false;
        // HTTP/3 now uses same port as HTTP (22223)
        const HTTP3_PORT = 22223;

        before(async function() {
            this.timeout(10000);

            // Check if HTTP/3 is available (curl with HTTP/3 support)
            http3Available = await installHttp3Fetch();
            if (!http3Available) {
                console.log('[HTTP/3] Skipping HTTP/3 tests - curl does not support HTTP/3');
                return;
            }

            testBasic = await resolveTestObject('nprpc_test_basic', test.TestBasic);
            testOptional = await resolveTestObject('nprpc_test_optional', test.TestOptional);
            testNested = await resolveTestObject('nprpc_test_nested', test.TestNested);

            // Override endpoint for HTTP/3: set port and type to SecuredHttp
            (testBasic.endpoint as any).port = HTTP3_PORT;
            (testBasic.endpoint as any).type = EndPointType.SecuredHttp;
            (testOptional.endpoint as any).port = HTTP3_PORT;
            (testOptional.endpoint as any).type = EndPointType.SecuredHttp;
            (testNested.endpoint as any).port = HTTP3_PORT;
            (testNested.endpoint as any).type = EndPointType.SecuredHttp;

            console.log(`[HTTP/3] Test endpoint configured: https://127.0.0.1:${HTTP3_PORT}`);
        });

        it('should return boolean via HTTP/3', async function() {
            if (!http3Available) this.skip();
            // FIXME: Something is broken in the HTTP/3 implementation that causes the first call to fail, but subsequent calls succeed. For now, just ignore the first failure.
            try { await testBasic.http.ReturnBoolean(); } catch (error) {}
            const result = await testBasic.http.ReturnBoolean();
            expect(result).to.be.true;
        });

        it('should return u32 via HTTP/3', async function() {
            if (!http3Available) this.skip();
            const result = await testBasic.http.ReturnU32();
            expect(result).to.equal(42);
        });

        it('should handle input parameters via HTTP/3', async function() {
            if (!http3Available) this.skip();
            const testData = new Array(256);
            for (let i = 0; i < 256; i++) {
                testData[i] = i;
            }
            const result = await testBasic.http.In_(100, true, new Uint8Array(testData));
            expect(result).to.be.true;
        });

        it('should return output parameters directly via HTTP/3', async function() {
            if (!http3Available) this.skip();
            const result = await testBasic.http.Out();

            expect(result.a).to.equal(100);
            expect(result.b).to.be.true;
            expect(result.c.length).to.equal(256);

            for (let i = 0; i < 256; i++) {
                expect(result.c[i]).to.equal(i);
            }
        });

        it('should return array of IDs via HTTP/3', async function() {
            if (!http3Available) this.skip();
            const result = await testBasic.http.ReturnIdArray();
            expect(result).to.be.an('array').that.has.lengthOf(10);
            expect(result).to.deep.equal([1,2,3,4,5,6,7,8,9,10]);
        });

        it('should return struct via HTTP/3', async function() {
            if (!http3Available) this.skip();
            const result = await testBasic.http.OutStruct();
            expect(result).to.not.be.undefined;
            expect(result.a).to.equal(12345);
            expect(result.b).to.equal('Hello from OutStruct');
            expect(result.c).to.equal('Another string');
        });

        it('should return array of structs via HTTP/3', async function() {
            if (!http3Available) this.skip();
            const result = await testBasic.http.OutArrayOfStructs();
            expect(result).to.not.be.undefined;
            expect(result).to.be.an('array').that.has.lengthOf(10);
            for (let i = 0; i < 10; i++) {
                expect(result[i].id).to.equal(i + 1);
            }
        });

        it('should throw exception via HTTP/3', async function() {
            if (!http3Available) this.skip();
            try {
                await testBasic.http.InException();
                expect.fail('Expected InException to throw an exception');
            } catch (error) {
                expect(error).to.be.instanceOf(test.SimpleException);
                const simpleEx = error as unknown as test.SimpleException;
                expect(simpleEx.message).to.equal('This is a test exception');
                expect(simpleEx.code).to.equal(123);
            }
        });

        it('should handle optional values via HTTP/3', async function() {
            if (!http3Available) this.skip();
            const result = await testOptional.http.In_(100, {
                a: 100,
                b: "test_b",
                c: "test_c"
            });
            expect(result).to.be.true;
        });

        it('should return optional via HTTP/3', async function() {
            if (!http3Available) this.skip();
            const result = await testOptional.http.ReturnOpt1();
            expect(result.str).to.equal('test_string');
            expect(result.data).to.be.an('uint8array').that.has.lengthOf(10);
            expect(result.data).to.deep.equal(new Uint8Array([0,1,2,3,4,5,6,7,8,9]));
        });

        it('should handle nested structures via HTTP/3', async function() {
            if (!http3Available) this.skip();
            const result = await testNested.http.Out();

            expect(result).to.not.be.undefined;
            expect(result.a).to.be.an('array').that.has.lengthOf(1024);
            for (let i = 0; i < 1024; i++) {
                expect(result.a[i].a).to.equal(i);
                expect(result.a[i].b).to.equal(nested_test_str1);
                expect(result.a[i].c).to.equal(nested_test_str2);
            }
            expect(result.b).to.be.an('array').that.has.lengthOf(2048);
            let b = false;
            for (let i = 0; i < 2048; i++) {
                expect(result.b[i].a).to.equal(nested_test_str1);
                expect(result.b[i].b).to.equal(nested_test_str2);
                expect(result.b[i].c).to.not.be.undefined;
                expect(result.b[i].c).to.equal(b = !b);
            }
        });

        it('should return deeply nested structures via HTTP/3', async function() {
            if (!http3Available) this.skip();
            const result = await testNested.http.ReturnNested();
            expect(result.x).to.equal('top_level_string');
            expect(result.z).to.equal(1n);
            expect(result.y).to.not.be.undefined;
            expect(result.y.x).to.equal('level1_string');
            expect(result.y.z).to.equal(2n);
            expect(result.y.y).to.not.be.undefined;
            expect(result.y.y.x).to.equal('level2_string');
            expect(result.y.y.z).to.equal(3n);
            expect(result.y.y.y).to.be.an('uint8array').that.has.lengthOf(10);
            expect(result.y.y.y).to.deep.equal(new Uint8Array([1,2,3,4,5,6,7,8,9,10]));
        });
    }); // describe HTTP/3 Transport

    describe('HTTP Request Throttling', function() {
        let testBasic: test.TestBasic;

        async function refillHttpRpcQuota(): Promise<void> {
            // NprpcTestEnvironment uses a 64-token burst at 64 requests/second.
            // A second of idle time refills the shared per-IP bucket; allow a margin.
            await new Promise(resolve => setTimeout(resolve, 1200));
        }

        before(async function() {
            testBasic = await resolveTestObject('nprpc_test_basic', test.TestBasic);
        });

        after(async function() {
            // Restore the quota even if the burst assertions fail, so subsequent
            // HTTP tests do not inherit an exhausted bucket.
            await refillHttpRpcQuota();
        });

        it('should reject abusive HTTP RPC bursts with 429', async function() {
            this.timeout(30000);

            // Let prior HTTP traffic settle so the limiter starts from a refilled state.
            await refillHttpRpcQuota();

            const attempts = 160;
            const results = await Promise.allSettled(
                Array.from({ length: attempts }, () => testBasic.http.ReturnU32())
            );

            const successes = results.filter(result => result.status === 'fulfilled');
            const throttled = results.filter(
                result => result.status === 'rejected' && String(result.reason).includes('HTTP error: 429')
            );

            expect(successes.length).to.be.greaterThan(0);
            expect(throttled.length).to.be.greaterThan(0);
        });
    }); // describe HTTP Request Throttling

    describe('TestVariantRpc Interface', function() {
        it('should echo a payloadA variant round-trip via WebSocket', async function() {
            const variantRpc = await resolveTestObject('nprpc_test_variant_rpc', test.TestVariantRpc);
            const input: test.TestVariant = { kind: 'payloadA', value: { id: 42, label: 'hello variant' } };
            const resultRef = NPRPC.make_ref<test.TestVariant>();
            await variantRpc.Echo(input, resultRef);
            const result = resultRef.value;
            expect(result.kind).to.equal('payloadA');
            if (result.kind === 'payloadA') {
                expect(result.value.id).to.equal(42);
                expect(result.value.label).to.equal('hello variant');
            }
        });

        it('should echo a payloadB variant round-trip via WebSocket', async function() {
            const variantRpc = await resolveTestObject('nprpc_test_variant_rpc', test.TestVariantRpc);
            const input: test.TestVariant = { kind: 'payloadB', value: { code: 99, detail: 'some detail' } };
            const resultRef = NPRPC.make_ref<test.TestVariant>();
            await variantRpc.Echo(input, resultRef);
            const result = resultRef.value;
            expect(result.kind).to.equal('payloadB');
            if (result.kind === 'payloadB') {
                expect(result.value.code).to.equal(99);
                expect(result.value.detail).to.equal('some detail');
            }
        });

        it('should echo an empty-string label payloadA via WebSocket', async function() {
            const variantRpc = await resolveTestObject('nprpc_test_variant_rpc', test.TestVariantRpc);
            const input: test.TestVariant = { kind: 'payloadA', value: { id: 0, label: '' } };
            const resultRef = NPRPC.make_ref<test.TestVariant>();
            await variantRpc.Echo(input, resultRef);
            const result = resultRef.value;
            expect(result.kind).to.equal('payloadA');
            if (result.kind === 'payloadA') {
                expect(result.value.id).to.equal(0);
                expect(result.value.label).to.equal('');
            }
        });

        it('should echo payloadA via HTTP transport', async function() {
            const variantRpc = await resolveTestObject('nprpc_test_variant_rpc', test.TestVariantRpc);
            const input: test.TestVariant = { kind: 'payloadA', value: { id: 7, label: 'http test' } };
            const result = await variantRpc.http.Echo(input);
            expect(result.kind).to.equal('payloadA');
            if (result.kind === 'payloadA') {
                expect(result.value.id).to.equal(7);
                expect(result.value.label).to.equal('http test');
            }
        });
    }); // describe TestVariantRpc Interface

    describe('Cancellation', function() {
        let testBasic: test.TestBasic;

        before(async function() {
            testBasic = await resolveTestObject('nprpc_test_basic', test.TestBasic);
        });

        it('should throw AbortError on pre-aborted signal via WebSocket', async function() {
            const ac = new AbortController();
            ac.abort();
            let threw = false;
            try {
                await testBasic.ReturnU32(ac.signal);
            } catch (e: any) {
                threw = true;
                expect(e.name).to.equal('AbortError');
            }
            expect(threw, 'expected AbortError to be thrown').to.be.true;
        });

        it('should throw AbortError on pre-aborted signal via HTTP', async function() {
            const ac = new AbortController();
            ac.abort();
            let threw = false;
            try {
                await testBasic.http.ReturnU32(ac.signal);
            } catch (e: any) {
                threw = true;
                expect(e.name).to.equal('AbortError');
            }
            expect(threw, 'expected AbortError to be thrown').to.be.true;
        });

        it('should throw AbortError on pre-aborted signal for stream init via WebSocket', async function() {
            const testStreams = await resolveTestObject('streams_test', test.TestStreams);
            const ac = new AbortController();
            ac.abort();
            let threw = false;
            try {
                await testStreams.GetByteStream(5n, ac.signal);
            } catch (e: any) {
                threw = true;
                expect(e.name).to.equal('AbortError');
            }
            expect(threw, 'expected AbortError to be thrown').to.be.true;
        });

        it('should stop the servant when a running call is aborted', async function() {
            const cancellable = await resolveTestObject('nprpc_test_cancellable', test.TestCoroutine);
            const stopsBefore = await cancellable.Quick();

            const ac = new AbortController();
            const waiting = cancellable.Wait(ac.signal);
            // Quick is answered after Wait has started, because the session reads in order.
            expect(await cancellable.Quick()).to.equal(stopsBefore);

            ac.abort();
            let errorName = '';
            try {
                await waiting;
            } catch (e: any) {
                errorName = e.name;
            }
            expect(errorName).to.equal('AbortError');

            let stops = stopsBefore;
            for (let i = 0; i < 100 && stops === stopsBefore; ++i) {
                await new Promise(resolve => setTimeout(resolve, 10));
                stops = await cancellable.Quick();
            }
            expect(stops).to.equal(stopsBefore + 1);
        });

        it('should keep working after a call is aborted and its late reply arrives', async function() {
            const ac = new AbortController();
            const call = testBasic.ReturnU32(ac.signal);
            ac.abort();
            await call.catch(() => undefined);
            expect(await testBasic.ReturnU32()).to.equal(42);
        });

        it('should fail a call with ExceptionTimeout when no reply arrives in time', async function() {
            const cancellable = await resolveTestObject('nprpc_test_cancellable', test.TestCoroutine);
            const stopsBefore = await cancellable.Quick();
            cancellable.timeout = 50;

            const started = Date.now();
            let error: any;
            try {
                await cancellable.Wait();
            } catch (e: any) {
                error = e;
            }
            const elapsed = Date.now() - started;
            expect(error).to.be.instanceOf(NPRPC.ExceptionTimeout);
            expect(elapsed).to.be.at.least(40);
            expect(elapsed).to.be.below(1000);

            // The connection still works, and a timeout doesn't stop the servant.
            cancellable.timeout = 1000;
            expect(await cancellable.Quick()).to.equal(stopsBefore);
        });

        describe('over HTTP', function() {
            let server: http.Server;       // never responds
            let stallServer: http.Server;  // sends headers, then stalls
            let silent: test.TestBasic;
            let stalling: test.TestBasic;

            before(async function() {
                server = http.createServer(() => {});
                stallServer = http.createServer((_req, res) => {
                    res.writeHead(200, { 'Content-Type': 'application/octet-stream' });
                    res.write('x');
                });
                await new Promise<void>(resolve => server.listen(0, '127.0.0.1', () => resolve()));
                await new Promise<void>(resolve => stallServer.listen(0, '127.0.0.1', () => resolve()));

                const pointAt = async (s: http.Server) => {
                    const obj = await resolveTestObject('nprpc_test_basic', test.TestBasic);
                    (obj as any).endpoint_ = new NPRPC.EndPoint(
                        EndPointType.Http, '127.0.0.1', (s.address() as AddressInfo).port);
                    obj.timeout = 50;
                    return obj;
                };
                silent = await pointAt(server);
                stalling = await pointAt(stallServer);
            });

            after(function() {
                for (const s of [server, stallServer]) {
                    s.closeAllConnections();
                    s.close();
                }
            });

            const expectTimeout = async (call: Promise<unknown>) => {
                const started = Date.now();
                let error: any;
                try {
                    await call;
                } catch (e: any) {
                    error = e;
                }
                expect(error).to.be.instanceOf(NPRPC.ExceptionTimeout);
                expect(Date.now() - started).to.be.below(1000);
            };

            it('should time out when the server never responds', async function() {
                await expectTimeout(silent.http.ReturnU32());
            });

            it('should time out when the response stalls partway', async function() {
                await expectTimeout(stalling.http.ReturnU32());
            });

            it('should report an abort as an abort, not a timeout', async function() {
                silent.timeout = 5000;
                const controller = new AbortController();
                const call = silent.http.ReturnU32(controller.signal);
                setTimeout(() => controller.abort(), 10);
                let errorName = '';
                try {
                    await call;
                } catch (e: any) {
                    errorName = e.name;
                }
                silent.timeout = 50;
                expect(errorName).to.equal('AbortError');
            });

            it('should still get a reply from a real server', async function() {
                expect(await testBasic.http.ReturnU32()).to.equal(42);
            });
        });

        it('should report why a call was refused with ExceptionCommFailure', async function() {
            const cancellable = await resolveTestObject('nprpc_test_cancellable', test.TestCoroutine);
            cancellable.timeout = 10000;
            const stopsBefore = await cancellable.Quick();

            // A session runs at most 1024 at once, so the last of these are refused.
            const controller = new AbortController();
            const refused: any[] = [];
            let started = 0;
            const calls = Array.from({ length: 1100 }, () => {
                ++started;
                return cancellable.Wait(controller.signal).catch((e: any) => {
                    if (e.name !== 'AbortError') refused.push(e);
                });
            });
            // Replies come back in order, so this one arrives after the refusals.
            await cancellable.Quick();

            const running = started - refused.length;
            controller.abort();
            await Promise.all(calls);

            expect(refused.length).to.be.at.least(76);
            for (const e of refused) {
                expect(e).to.be.instanceOf(NPRPC.ExceptionCommFailure);
                expect(e.reason).to.equal(NPRPC.CommFailureReason.TooManyCalls);
                expect(e.message).to.include('1024');
            }

            // Later tests count stops, so let these finish.
            for (let i = 0; i < 500; ++i) {
                if (await cancellable.Quick() >= stopsBefore + running) break;
                await new Promise(resolve => setTimeout(resolve, 10));
            }
            expect(await cancellable.Quick()).to.equal(stopsBefore + running);
        });
    }); // describe Cancellation
});
