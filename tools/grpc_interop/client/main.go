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
	"io"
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

	// 7. Server streaming: one request, three answers, in order, on one call. The shape cannot be
	// read off the wire, so this is also the leg that says the registration and the descriptor
	// agree about it.
	{
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		stream, err := connection.NewStream(ctx,
			&grpc.StreamDesc{ServerStreams: true}, "/tinyrpc.interop.Interop/ServerStream")
		if err != nil {
			fail("ServerStream could not be opened: %v", err)
		}
		if err := stream.SendMsg(&payload{body: []byte("tick"), size: 3}); err != nil {
			fail("ServerStream could not send its request: %v", err)
		}
		if err := stream.CloseSend(); err != nil {
			fail("ServerStream could not half-close: %v", err)
		}
		for index := 0; index < 3; index++ {
			var reply payload
			if err := stream.RecvMsg(&reply); err != nil {
				fail("ServerStream message %d: %v", index, err)
			}
			if want := fmt.Sprintf("tick#%d", index); string(reply.body) != want {
				fail("ServerStream message %d is %q, expected %q", index, reply.body, want)
			}
		}
		if err := stream.RecvMsg(&payload{}); err != io.EOF {
			fail("ServerStream ended with %v after three messages, expected io.EOF", err)
		}
		passed.ok("ServerStream answers three messages in order on one call")
	}

	// 8. Client streaming: many requests, one answer, and the answer names what arrived. A client
	// that sends five messages and is answered "abc" is the only way to see the queue kept them
	// all rather than the last one.
	{
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		stream, err := connection.NewStream(ctx,
			&grpc.StreamDesc{ClientStreams: true}, "/tinyrpc.interop.Interop/ClientStream")
		if err != nil {
			fail("ClientStream could not be opened: %v", err)
		}
		parts := []string{"one", "-", "two", "-", "three"}
		for _, part := range parts {
			if err := stream.SendMsg(&payload{body: []byte(part)}); err != nil {
				fail("ClientStream could not send %q: %v", part, err)
			}
		}
		if err := stream.CloseSend(); err != nil {
			fail("ClientStream could not half-close: %v", err)
		}
		var reply payload
		if err := stream.RecvMsg(&reply); err != nil {
			fail("ClientStream was not answered: %v", err)
		}
		if want := strings.Join(parts, ""); string(reply.body) != want {
			fail("ClientStream answered %q, expected %q", reply.body, want)
		}
		passed.ok("ClientStream answers once, with every message it was sent, in order")
	}

	// 9. Bidirectional: a reply for each request, read before the next one is sent. An echo that
	// answered after the half-close would still pass a count check and would not be bidirectional.
	{
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		stream, err := connection.NewStream(ctx,
			&grpc.StreamDesc{ServerStreams: true, ClientStreams: true},
			"/tinyrpc.interop.Interop/BidiStream")
		if err != nil {
			fail("BidiStream could not be opened: %v", err)
		}
		for index := 0; index < 3; index++ {
			body := []byte(fmt.Sprintf("turn-%d", index))
			if err := stream.SendMsg(&payload{body: body}); err != nil {
				fail("BidiStream could not send turn %d: %v", index, err)
			}
			var reply payload
			if err := stream.RecvMsg(&reply); err != nil {
				fail("BidiStream was not answered for turn %d: %v", index, err)
			}
			if !bytes.Equal(reply.body, body) {
				fail("BidiStream answered %q to turn %d, expected %q", reply.body, index, body)
			}
		}
		if err := stream.CloseSend(); err != nil {
			fail("BidiStream could not half-close: %v", err)
		}
		if err := stream.RecvMsg(&payload{}); err != io.EOF {
			fail("BidiStream ended with %v after three turns, expected io.EOF", err)
		}
		passed.ok("BidiStream answers each request before the next one is sent")
	}

	// 10. Backpressure: the server writes sixteen 8 KiB messages without reading again, which is
	// more than the 64 KiB default window, and this client reads slower than that. Nothing may be
	// lost and the call must not stall: a window update the endpoint forgot to send would hang
	// here until the deadline rather than fail loudly, which is why the count is checked.
	{
		const messages = 16
		const chunk = 8192
		ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
		defer cancel()
		stream, err := connection.NewStream(ctx,
			&grpc.StreamDesc{ServerStreams: true}, "/tinyrpc.interop.Interop/Window")
		if err != nil {
			fail("Window could not be opened: %v", err)
		}
		request := &payload{body: bytes.Repeat([]byte{'w'}, chunk), size: messages}
		if err := stream.SendMsg(request); err != nil {
			fail("Window could not send its request: %v", err)
		}
		if err := stream.CloseSend(); err != nil {
			fail("Window could not half-close: %v", err)
		}
		received := 0
		for {
			var reply payload
			err := stream.RecvMsg(&reply)
			if err == io.EOF {
				break
			}
			if err != nil {
				fail("Window message %d: %v", received, err)
			}
			if len(reply.body) != chunk {
				fail("Window message %d is %d bytes, expected %d", received, len(reply.body), chunk)
			}
			received++
			time.Sleep(10 * time.Millisecond)
		}
		if received != messages {
			fail("Window delivered %d messages, expected %d", received, messages)
		}
		passed.ok(fmt.Sprintf("Window delivers %d x %d bytes to a reader slower than the writer",
			messages, chunk))
	}

	// 11. Cancel: the peer stops a call that is still streaming, sees Canceled, and the connection
	// it was on still works. A cancel that took the connection with it would be invisible to a leg
	// that stopped at the status code.
	{
		ctx, cancel := context.WithCancel(context.Background())
		stream, err := connection.NewStream(ctx,
			&grpc.StreamDesc{ServerStreams: true}, "/tinyrpc.interop.Interop/ServerStream")
		if err != nil {
			fail("ServerStream could not be opened to cancel it: %v", err)
		}
		// One message every 200 ms, so the call is certainly still streaming when it is cancelled.
		if err := stream.SendMsg(&payload{body: []byte("slow"), size: 50, sleepMs: 200}); err != nil {
			fail("ServerStream could not send its request: %v", err)
		}
		if err := stream.CloseSend(); err != nil {
			fail("ServerStream could not half-close: %v", err)
		}
		var first payload
		if err := stream.RecvMsg(&first); err != nil {
			fail("ServerStream's first message: %v", err)
		}
		cancel()
		var extra payload
		err = stream.RecvMsg(&extra)
		state, isStatus := status.FromError(err)
		if !isStatus || state.Code() != codes.Canceled {
			fail("a cancelled stream returned %v, expected Canceled", err)
		}
		afterCtx, afterCancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer afterCancel()
		var reply payload
		if err := connection.Invoke(afterCtx, "/tinyrpc.interop.Interop/Echo",
			&payload{body: []byte("after")}, &reply); err != nil {
			fail("the connection did not survive a cancelled stream: %v", err)
		}
		passed.ok("a cancel ends the stream as Canceled and the connection still answers")
	}

	// 12. A deadline on a stream, not on a unary call: twenty messages at 200 ms each against a
	// 300 ms budget, so the call cannot finish in time. The endpoint has to end it rather than let
	// the handler keep writing into a call nobody is waiting for.
	{
		ctx, cancel := context.WithTimeout(context.Background(), 300*time.Millisecond)
		defer cancel()
		stream, err := connection.NewStream(ctx,
			&grpc.StreamDesc{ServerStreams: true}, "/tinyrpc.interop.Interop/ServerStream")
		if err != nil {
			fail("ServerStream could not be opened under a deadline: %v", err)
		}
		if err := stream.SendMsg(&payload{body: []byte("late"), size: 20, sleepMs: 200}); err != nil {
			fail("ServerStream could not send its request: %v", err)
		}
		if err := stream.CloseSend(); err != nil {
			fail("ServerStream could not half-close: %v", err)
		}
		started := time.Now()
		received := 0
		for {
			var reply payload
			if err = stream.RecvMsg(&reply); err != nil {
				break
			}
			received++
		}
		state, isStatus := status.FromError(err)
		if !isStatus || state.Code() != codes.DeadlineExceeded {
			fail("a stream past its deadline returned %v, expected DeadlineExceeded", err)
		}
		if received == 0 {
			fail("the stream ended before its first message; the deadline was not the reason")
		}
		if elapsed := time.Since(started); elapsed > 2*time.Second {
			fail("the stream's deadline took %v, expected about 300ms", elapsed)
		}
		passed.ok(fmt.Sprintf("a stream obeys its deadline: %d message(s) then DeadlineExceeded",
			received))
	}

	fmt.Printf("grpc-go client passed %d checks\n", passed.passed)
}

func fail(format string, arguments ...any) {
	fmt.Fprintf(os.Stderr, "FAIL: "+format+"\n", arguments...)
	os.Exit(1)
}
