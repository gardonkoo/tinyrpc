// A gRPC endpoint from another language stack, for the one leg this harness could not make until
// the client facade existed: tinyrpc as the caller, grpc-go as the answer.
//
// Why not generated stubs: the same argument the Go client next door makes. The fixture's three
// messages are a bytes field and two int32s, so a small codec says the same thing without protoc,
// protoc-gen-go and their versions in the build. What this program exercises is grpc-go's server
// transport -- the HPACK it produces, its flow control, the trailers it writes -- and
// `grpc.ForceServerCodec` puts this codec on the wire without asking protoc anything.
//
// The three methods are the three shapes a unary call has to survive: bytes that come back
// unchanged, a status that is not OK, and an answer larger than the default window.
package main

import (
	"context"
	"flag"
	"fmt"
	"net"
	"os"
	"os/signal"
	"syscall"

	"google.golang.org/grpc"
	"google.golang.org/grpc/codes"
	// gRPC-Go registers no compressor of its own: a `grpc-encoding: gzip` request is refused with
	// UNIMPLEMENTED unless something imports the codec, which is a link-time decision and not a
	// runtime one. The facade leg sends exactly that request, so without this blank import the
	// endpoint would reject the very call the leg exists to make.
	_ "google.golang.org/grpc/encoding/gzip"
	"google.golang.org/grpc/status"
)

// payload is `tinyrpc.interop.Request` and `Reply`: bytes body (1), int32 size (2), int32
// sleep_ms (3). One struct serves both directions because a reply only ever carries `body`.
type payload struct {
	body []byte
	size int32
}

// codec is a grpc codec for `payload`, dispatched on type. Deliberately hand written: see the note
// at the top.
type codec struct{}

func (codec) Name() string { return "proto" }

func (codec) Marshal(value any) ([]byte, error) {
	typed, ok := value.(*payload)
	if !ok {
		return nil, fmt.Errorf("interop codec has no encoder for %T", value)
	}
	out := appendStringField(nil, 1, typed.body)
	if typed.size != 0 {
		out = appendVarintField(out, 2, uint64(uint32(typed.size)))
	}
	return out, nil
}

func (codec) Unmarshal(data []byte, value any) error {
	typed, ok := value.(*payload)
	if !ok {
		return fmt.Errorf("interop codec has no decoder for %T", value)
	}
	return decodePayload(data, typed)
}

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
		case field == 2 && wire == 0:
			value, size := readVarint(data[offset:])
			if size == 0 {
				return fmt.Errorf("truncated varint field %d", field)
			}
			offset += size
			into.size = int32(value)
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
	case 5:
		if len(data) < 4 {
			return 0, fmt.Errorf("truncated fixed32")
		}
		return 4, nil
	case 1:
		if len(data) < 8 {
			return 0, fmt.Errorf("truncated fixed64")
		}
		return 8, nil
	default:
		return 0, fmt.Errorf("unsupported wire type %d", wire)
	}
}

// pattern is the answer `Big` builds: 26 letters repeated, so a truncation anywhere is a byte that
// does not match its own offset.
func pattern(size int) []byte {
	out := make([]byte, size)
	for index := range out {
		out[index] = byte('a' + index%26)
	}
	return out
}

type interopServer struct{}

// interopService is what RegisterService checks the implementation against. Empty, because the
// methods are reached through the handlers below and never through a generated interface.
type interopService interface{}

func unary(srv any, fullMethod string, interceptor grpc.UnaryServerInterceptor, in *payload,
	answer func(*payload) (any, error)) (any, error) {
	if interceptor == nil {
		return answer(in)
	}
	info := &grpc.UnaryServerInfo{Server: srv, FullMethod: fullMethod}
	handler := func(_ context.Context, request any) (any, error) {
		typed, ok := request.(*payload)
		if !ok {
			return nil, status.Error(codes.Internal, "interop handler was handed the wrong message")
		}
		return answer(typed)
	}
	return interceptor(context.Background(), in, info, handler)
}

func echoHandler(srv any, _ context.Context, dec func(any) error,
	interceptor grpc.UnaryServerInterceptor) (any, error) {
	in := &payload{}
	if err := dec(in); err != nil {
		return nil, err
	}
	return unary(srv, "/tinyrpc.interop.Interop/Echo", interceptor, in,
		func(request *payload) (any, error) { return &payload{body: request.body}, nil })
}

func failHandler(srv any, _ context.Context, dec func(any) error,
	interceptor grpc.UnaryServerInterceptor) (any, error) {
	in := &payload{}
	if err := dec(in); err != nil {
		return nil, err
	}
	return unary(srv, "/tinyrpc.interop.Interop/Fail", interceptor, in,
		func(*payload) (any, error) {
			return nil, status.Error(codes.NotFound, "refuses this call")
		})
}

func bigHandler(srv any, _ context.Context, dec func(any) error,
	interceptor grpc.UnaryServerInterceptor) (any, error) {
	in := &payload{}
	if err := dec(in); err != nil {
		return nil, err
	}
	return unary(srv, "/tinyrpc.interop.Interop/Big", interceptor, in,
		func(request *payload) (any, error) {
			return &payload{body: pattern(int(request.size))}, nil
		})
}

var interopDesc = grpc.ServiceDesc{
	ServiceName: "tinyrpc.interop.Interop",
	HandlerType: (*interopService)(nil),
	Methods: []grpc.MethodDesc{
		{MethodName: "Echo", Handler: echoHandler},
		{MethodName: "Fail", Handler: failHandler},
		{MethodName: "Big", Handler: bigHandler},
	},
	Streams:  []grpc.StreamDesc{},
	Metadata: "interop.proto",
}

func main() {
	listen := flag.String("listen", "127.0.0.1", "address to bind")
	port := flag.Int("port", 0, "port to bind; 0 lets the kernel pick one")
	flag.Parse()

	listener, err := net.Listen("tcp", fmt.Sprintf("%s:%d", *listen, *port))
	if err != nil {
		fmt.Fprintf(os.Stderr, "listen: %v\n", err)
		os.Exit(1)
	}
	server := grpc.NewServer(grpc.ForceServerCodec(codec{}))
	server.RegisterService(&interopDesc, &interopServer{})
	// The harness reads this line rather than guessing a port, so it is printed before Serve and
	// flushed: a buffered line a reader never sees is the same as no line at all.
	fmt.Printf("grpc interop go server listening on %s\n", listener.Addr().String())
	_ = os.Stdout.Sync()

	stopping := make(chan os.Signal, 1)
	signal.Notify(stopping, syscall.SIGTERM, syscall.SIGINT)
	go func() {
		<-stopping
		server.GracefulStop()
	}()
	if err := server.Serve(listener); err != nil {
		fmt.Fprintf(os.Stderr, "serve: %v\n", err)
		os.Exit(1)
	}
}
