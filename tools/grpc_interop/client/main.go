// A client from another language stack, on the other side of a real socket.
//
// Why not generated stubs: the fixture's three messages are a bytes field and two int32s, so a
// small codec says the same thing without protoc, protoc-gen-go and their versions in the build.
// What this program is actually exercising is grpc-go's transport -- HPACK, flow control,
// trailers, deadlines -- and `grpc.ForceCodec` puts this codec on its client channel without
// touching any of that. A generated stub would exercise the same wire and the same code, plus a
// codegen step that can break for reasons unrelated to this repository.
//
// Every check is a claim about the endpoint that a unit test in C++ cannot make, because the
// client is the other implementation.
package main

import (
	"bytes"
	"context"
	"flag"
	"fmt"
	"os"
	"strings"
	"time"

	"google.golang.org/grpc"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/credentials/insecure"
	"google.golang.org/grpc/metadata"
	"google.golang.org/grpc/status"
)

// payload is `tinyrpc.interop.Request` and `Reply`: bytes body (1), int32 size (2), int32
// sleep_ms (3). One struct serves both directions because a reply only ever carries `body`.
type payload struct {
	body    []byte
	size    int32
	sleepMs int32
}

// codec is a grpc codec for `payload` and for the two health messages, dispatched on type. It is
// deliberately hand written: see the note at the top.
type codec struct{}

func (codec) Name() string { return "proto" }

func (codec) Marshal(value any) ([]byte, error) {
	switch typed := value.(type) {
	case *payload:
		out := appendStringField(nil, 1, typed.body)
		if typed.size != 0 {
			out = appendVarintField(out, 2, uint64(uint32(typed.size)))
		}
		if typed.sleepMs != 0 {
			out = appendVarintField(out, 3, uint64(uint32(typed.sleepMs)))
		}
		return out, nil
	case *healthRequest:
		return appendStringField(nil, 1, []byte(typed.service)), nil
	default:
		return nil, fmt.Errorf("interop codec has no encoder for %T", value)
	}
}

func (codec) Unmarshal(data []byte, value any) error {
	switch typed := value.(type) {
	case *payload:
		return decodePayload(data, typed)
	case *healthReply:
		return decodeHealthReply(data, typed)
	default:
		return fmt.Errorf("interop codec has no decoder for %T", value)
	}
}

type healthRequest struct{ service string }

type healthReply struct{ status int32 }

// appendVarint writes one protobuf varint, the encoding every field number and length uses.
func appendVarint(out []byte, value uint64) []byte {
	for value > 0x7f {
		out = append(out, byte(value&0x7f)|0x80)
		value >>= 7
	}
	return append(out, byte(value))
}

func appendStringField(out []byte, field uint32, value []byte) []byte {
	out = appendVarint(out, uint64(field)<<3|2)
	out = appendVarint(out, uint64(len(value)))
	return append(out, value...)
}

func appendVarintField(out []byte, field uint32, value uint64) []byte {
	out = appendVarint(out, uint64(field)<<3|0)
	return appendVarint(out, value)
}

func decodePayload(data []byte, into *payload) error {
	*into = payload{}
	for offset := 0; offset < len(data); {
		key, read := readVarint(data[offset:])
		if read == 0 {
			return fmt.Errorf("truncated tag at %d", offset)
		}
		offset += read
		field, wire := key>>3, key&7
		switch {
		case field == 1 && wire == 2:
			length, size := readVarint(data[offset:])
			if size == 0 || offset+size+int(length) > len(data) {
				return fmt.Errorf("truncated body field")
			}
			offset += size
			into.body = append([]byte(nil), data[offset:offset+int(length)]...)
			offset += int(length)
		case (field == 2 || field == 3) && wire == 0:
			value, size := readVarint(data[offset:])
			if size == 0 {
				return fmt.Errorf("truncated varint field %d", field)
			}
			offset += size
			if field == 2 {
				into.size = int32(value)
			} else {
				into.sleepMs = int32(value)
			}
		default:
			skipped, err := skipField(data[offset:], wire)
			if err != nil {
				return err
			}
			offset += skipped
		}
	}
	return nil
}

func decodeHealthReply(data []byte, into *healthReply) error {
	*into = healthReply{}
	for offset := 0; offset < len(data); {
		key, read := readVarint(data[offset:])
		if read == 0 {
			return fmt.Errorf("truncated tag at %d", offset)
		}
		offset += read
		if key>>3 == 1 && key&7 == 0 {
			value, size := readVarint(data[offset:])
			if size == 0 {
				return fmt.Errorf("truncated health status")
			}
			offset += size
			into.status = int32(value)
			continue
		}
		skipped, err := skipField(data[offset:], key&7)
		if err != nil {
			return err
		}
		offset += skipped
	}
	return nil
}

func readVarint(data []byte) (uint64, int) {
	var value uint64
	for index, byteValue := range data {
		if index > 9 {
			return 0, 0
		}
		value |= uint64(byteValue&0x7f) << (7 * index)
		if byteValue&0x80 == 0 {
			return value, index + 1
		}
	}
	return 0, 0
}

func skipField(data []byte, wire uint64) (int, error) {
	switch wire {
	case 0:
		_, size := readVarint(data)
		if size == 0 {
			return 0, fmt.Errorf("truncated varint")
		}
		return size, nil
	case 2:
		length, size := readVarint(data)
		if size == 0 || size+int(length) > len(data) {
			return 0, fmt.Errorf("truncated length-delimited field")
		}
		return size + int(length), nil
	default:
		return 0, fmt.Errorf("wire type %d is not in these messages", wire)
	}
}

// checks counts what has been proven, so the run prints a number a reader can compare against the
// count in the script rather than a wall of successes.
type checks struct{ passed int }

func (c *checks) ok(what string) {
	c.passed++
	fmt.Printf("  ok  %s\n", what)
}

func main() {
	address := flag.String("address", "127.0.0.1:50051", "host:port of the fixture")
	flag.Parse()

	connection, err := grpc.NewClient(*address,
		grpc.WithTransportCredentials(insecure.NewCredentials()),
		grpc.WithDefaultCallOptions(grpc.ForceCodec(codec{})))
	if err != nil {
		fmt.Fprintf(os.Stderr, "cannot dial %s: %v\n", *address, err)
		os.Exit(1)
	}
	defer connection.Close()

	passed := &checks{}
	fmt.Printf("grpc-go client against %s\n", *address)

	// 1. A unary call round trips its bytes.
	{
		body := []byte("grpc-go says hello")
		var reply payload
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		if err := connection.Invoke(ctx, "/tinyrpc.interop.Interop/Echo", &payload{body: body}, &reply); err != nil {
			fail("Echo failed: %v", err)
		}
		if !bytes.Equal(reply.body, body) {
			fail("Echo returned %q, expected %q", reply.body, body)
		}
		passed.ok("Echo round trips its bytes")
	}

	// 2. A non-OK status reaches the client with its message, as one status.
	{
		var reply payload
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		err := connection.Invoke(ctx, "/tinyrpc.interop.Interop/Fail", &payload{}, &reply)
		state, isStatus := status.FromError(err)
		if !isStatus {
			fail("Fail returned a non-status error: %v", err)
		}
		if state.Code() != codes.NotFound {
			fail("Fail returned %v, expected NotFound", state.Code())
		}
		if !strings.Contains(state.Message(), "refuses this call") {
			fail("Fail message %q does not name the refusal", state.Message())
		}
		passed.ok("Fail arrives as NotFound with its message")
	}

	// 3. A response past the default window arrives whole and in the bytes that were sent.
	{
		const size = 300000
		var reply payload
		ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
		defer cancel()
		if err := connection.Invoke(ctx, "/tinyrpc.interop.Interop/Big", &payload{size: size}, &reply); err != nil {
			fail("Big failed: %v", err)
		}
		if len(reply.body) != size {
			fail("Big returned %d bytes, expected %d", len(reply.body), size)
		}
		for index, value := range reply.body {
			if want := byte('a' + index%26); value != want {
				fail("Big byte %d is %q, expected %q", index, value, want)
			}
		}
		passed.ok(fmt.Sprintf("Big returns %d bytes past the flow-control window, unaltered", size))
	}

	// 4. Request metadata reaches the handler, and reply metadata reaches this client.
	{
		var reply payload
		var headers metadata.MD
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		ctx = metadata.AppendToOutgoingContext(ctx, "x-interop-token", "go-client")
		if err := connection.Invoke(ctx, "/tinyrpc.interop.Interop/EchoMeta", &payload{},
			&reply, grpc.Header(&headers)); err != nil {
			fail("EchoMeta failed: %v", err)
		}
		echoed := headers.Get("x-interop-echo")
		if len(echoed) != 1 || echoed[0] != "go-client" {
			fail("EchoMeta answered x-interop-echo=%v, expected [go-client]", echoed)
		}
		passed.ok("request metadata reaches the handler and comes back as reply metadata")
	}

	// 5. The standard health service answers for the fixture's own service.
	{
		var reply healthReply
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		if err := connection.Invoke(ctx, "/grpc.health.v1.Health/Check",
			&healthRequest{service: "tinyrpc.interop.Interop"}, &reply); err != nil {
			fail("Health/Check failed: %v", err)
		}
		// 1 is SERVING in `grpc.health.v1.HealthCheckResponse.ServingStatus`.
		if reply.status != 1 {
			fail("Health/Check answered status %d, expected 1 (SERVING)", reply.status)
		}
		passed.ok("grpc.health.v1.Health/Check reports SERVING")
	}

	// 6. A deadline this client sets ends the call at the client, not after the server answers.
	{
		var reply payload
		ctx, cancel := context.WithTimeout(context.Background(), 300*time.Millisecond)
		defer cancel()
		started := time.Now()
		err := connection.Invoke(ctx, "/tinyrpc.interop.Interop/Sleep", &payload{sleepMs: 3000}, &reply)
		if state, isStatus := status.FromError(err); !isStatus || state.Code() != codes.DeadlineExceeded {
			fail("Sleep under a 300ms deadline returned %v, expected DeadlineExceeded", err)
		}
		if elapsed := time.Since(started); elapsed > 2*time.Second {
			fail("the deadline took %v to fail, expected about 300ms", elapsed)
		}
		passed.ok("a deadline the server does not honour ends the call at the client")
	}

	fmt.Printf("grpc-go client passed %d checks\n", passed.passed)
}

func fail(format string, arguments ...any) {
	fmt.Fprintf(os.Stderr, "FAIL: "+format+"\n", arguments...)
	os.Exit(1)
}
