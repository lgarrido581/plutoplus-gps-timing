// Real daemon main + actual libzmq REP/REQ; only hardware entry points are stubs.
#define RELEASE_FIXTURE_ONLY
#define RELEASE_REAL_ZMQ
#include "test_release.cpp"
#include "rep_fixture.h"

static std::string rpc(void *s,const std::string &body) {
 if(zmq_send(s,body.data(),body.size(),0)<0) throw std::runtime_error("send");
 char b[4096];int n=zmq_recv(s,b,sizeof b,0);
 if(n<0) throw std::runtime_error("recv timeout/error");
 int more=0;size_t size=sizeof more;zmq_getsockopt(s,ZMQ_RCVMORE,&more,&size);
 if(more) throw std::runtime_error("must reply one frame");
 reply.assign(b,n);return reply;
}
int main() {
 const char *tmp=getenv("TMPDIR");
 if(!tmp || !*tmp) return 1;
 std::string serial=std::string(tmp)+"/release-serial", id=std::string(tmp)+"/release-id";
 std::string ep;
 pid_t child;
 try { child=start_fixture(serial,id,ep); }
 catch(const std::exception &e) { std::cerr<<"FAIL "<<e.what()<<"\n";return 1; }
 void *ctx=zmq_ctx_new();void *a=zmq_socket(ctx,ZMQ_REQ),*b=zmq_socket(ctx,ZMQ_REQ);
 int timeout=3000,linger=0;
 for(void *s:{a,b}) {zmq_setsockopt(s,ZMQ_RCVTIMEO,&timeout,sizeof timeout);zmq_setsockopt(s,ZMQ_SNDTIMEO,&timeout,sizeof timeout);zmq_setsockopt(s,ZMQ_LINGER,&linger,sizeof linger);zmq_connect(s,ep.c_str());}
 int result=0;
 try {
  rpc(a,"ping");check(reply.find("stream_release")!=std::string::npos,"capability");
  const std::string begin="{\"op\":\"stream_start\",\"connect\":\""+receiver+"\",\"freq_hz\":100000000,\"sample_rate_hz\":1000000}";
  std::string old=jstr(rpc(a,begin),"stream_generation");check(!old.empty(),"initial token");
  rpc(b,"stream_stop");std::string current=jstr(rpc(b,begin),"stream_generation");check(old!=current,"same receiver restart must replace token");
  rpc(a,request(old));check(reply.find("\"error\"")!=std::string::npos,"stale release must refuse");
  rpc(b,"stream_status");check(jstr(reply,"state")=="streaming"&&jstr(reply,"stream_generation")==current,"other-client replacement survives stale release");
  rpc(a,request(current));check(reply.find("\"ok\":true")!=std::string::npos,"matching atomic release must dispatch");
  rpc(b,"stream_status");check(jstr(reply,"state")=="idle","release completed before next command");
  current=jstr(rpc(b,begin),"stream_generation");
  rpc(b,"tx_start");rpc(a,request(current));check(reply.find("cyclic TX running")!=std::string::npos,"TX command boundary must protect RX");
  rpc(b,"stream_status");check(jstr(reply,"state")=="streaming","TX refusal leaves stream");
  rpc(b,"tx_stop");rpc(a,request(current));check(reply.find("\"ok\":true")!=std::string::npos,"release after TX stopped");
  std::cout<<"PASS actual_REP_two_clients_command_boundaries (hardware stubs)\n";
 } catch(const std::exception&e) { std::cerr<<"FAIL "<<e.what()<<"\n";result=1; }
 bool stopped=stop_fixture(child,ctx,ep);zmq_close(a);zmq_close(b);zmq_ctx_term(ctx);
 if(!stopped) { std::cerr<<"FAIL daemon did not exit cleanly\n";return 1; }
 return result;
}
