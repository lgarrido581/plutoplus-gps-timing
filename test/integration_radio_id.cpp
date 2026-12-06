// Real daemon main + actual libzmq REP/REQ: radio_id is loaded once at startup from
// injected paths (--serial-file / --radio-id-file). Hardware entry points are stubs.
#define RELEASE_FIXTURE_ONLY
#define RELEASE_REAL_ZMQ
#include "test_release.cpp"
#include "rep_fixture.h"
#include <sys/stat.h>
#include <vector>
static std::string rpc(void *s,const std::string &body) {
 if(zmq_send(s,body.data(),body.size(),0)<0) throw std::runtime_error("send");
 char b[4096];int n=zmq_recv(s,b,sizeof b,0);
 if(n<0) throw std::runtime_error("recv timeout/error");
 int more=0;size_t size=sizeof more;zmq_getsockopt(s,ZMQ_RCVMORE,&more,&size);
 if(more) throw std::runtime_error("must reply one frame");
 reply.assign(b,n);return reply;
}
static void put(const std::string &path,const std::string &data) {
 FILE *f=fopen(path.c_str(),"wb");if(!f) throw std::runtime_error("fixture "+path);
 if(fwrite(data.data(),1,data.size(),f)!=data.size()) throw std::runtime_error("fixture write");
 fclose(f);
}
static std::string read_all(const std::string &path) {
 FILE *f=fopen(path.c_str(),"rb");if(!f) return "<missing>";
 std::string o;char b[256];size_t n;while((n=fread(b,1,sizeof b,f))>0) o.append(b,n);
 fclose(f);return o;
}
static std::string field(const std::string &r) {   // value of "radio_id":"..." or "<absent>"
 size_t p=r.find("\"radio_id\":\"");if(p==std::string::npos) return "<absent>";
 p+=12;return r.substr(p,r.find('"',p)-p);
}
// One daemon lifetime: start, run the client steps, SIGTERM, require clean exit 0.
template<class F> static void lifetime(const std::string &serial,const std::string &idfile,F steps) {
 std::string ep;
 pid_t child=start_fixture(serial,idfile,ep);
 void *ctx=zmq_ctx_new(),*s=zmq_socket(ctx,ZMQ_REQ);
 int timeout=3000,linger=0;
 zmq_setsockopt(s,ZMQ_RCVTIMEO,&timeout,sizeof timeout);zmq_setsockopt(s,ZMQ_SNDTIMEO,&timeout,sizeof timeout);
 zmq_setsockopt(s,ZMQ_LINGER,&linger,sizeof linger);zmq_connect(s,ep.c_str());
 std::string err;
 try { steps(s); } catch(const std::exception &e) { err=e.what(); }
 bool stopped=stop_fixture(child,ctx,ep);zmq_close(s);zmq_ctx_term(ctx);
 if(!err.empty()) throw std::runtime_error(err);
 if(!stopped) throw std::runtime_error("daemon must exit cleanly");
}
int main() {
 try {
  const char *t=getenv("TMPDIR");std::string pat=std::string(t&&*t?t:"/tmp")+"/radio-id-int.XXXXXX";
  std::vector<char> b(pat.begin(),pat.end());b.push_back(0);
  if(!mkdtemp(b.data())) throw std::runtime_error("mkdtemp");
  std::string d=b.data(),serial=d+"/serial.txt",idfile=d+"/dsn-control/radio-id";
  // 1. serial.txt wins, trimmed; read ONCE at startup (later edits not seen).
  put(serial,"  SN-0123 ABCD  \n");
  lifetime(serial,idfile,[&](void *s){
   check(field(rpc(s,"ping"))=="SN-0123 ABCD","bare ping must carry trimmed serial");
   put(serial,"CHANGED\n");
   check(field(rpc(s,"{\"op\":\"ping\"}"))=="SN-0123 ABCD","radio_id is read once at startup");
   check(field(rpc(s,"stream_status"))=="<absent>"&&field(rpc(s,"tx_status"))=="<absent>","only ping carries radio_id");
  });
  check(read_all(idfile)=="<missing>","serial path must not create radio-id");
  // 2. no serial: generated id created on first start, identical on restart.
  unlink(serial.c_str());std::string first;
  lifetime(serial,idfile,[&](void *s){ first=field(rpc(s,"ping")); });
  check(first.size()==32&&first.find_first_not_of("0123456789abcdef")==std::string::npos,"generated 128-bit hex id");
  check(read_all(idfile)==first+"\n","generated id persisted");
  lifetime(serial,idfile,[&](void *s){ check(field(rpc(s,"ping"))==first,"id must survive daemon restart"); });
  // 3. storage unusable: daemon still serves, ping omits radio_id.
  lifetime(d+"/none/serial.txt",d+"/none/dsn-control/radio-id",[&](void *s){
   check(field(rpc(s,"ping"))=="<absent>","unavailable identity must omit radio_id");
   check(reply.find("\"pong\":true")!=std::string::npos,"daemon still answers");
  });
  // 4. A dangling final entry is invalid, not absent, and is never replaced.
  check(unlink(idfile.c_str())==0&&symlink("missing-target",idfile.c_str())==0,"dangling identity fixture");
  lifetime(serial,idfile,[&](void *s){check(field(rpc(s,"ping"))=="<absent>","dangling identity omitted by actual daemon");});
  struct stat st;check(lstat(idfile.c_str(),&st)==0&&S_ISLNK(st.st_mode),"dangling identity untouched by actual daemon");
  // 5. An unowned FIFO at the old temp path must neither block nor be reused.
  check(unlink(idfile.c_str())==0&&mkfifo((idfile+".tmp").c_str(),0600)==0,"legacy tmp fifo fixture");
  lifetime(serial,idfile,[&](void *s){first=field(rpc(s,"ping"));check(first.size()==32,"tmp fifo must not block startup");});
  check(lstat((idfile+".tmp").c_str(),&st)==0&&S_ISFIFO(st.st_mode)&&read_all(idfile)==first+"\n","unowned fifo unchanged; identity persisted");
  lifetime(serial,idfile,[&](void *s){check(field(rpc(s,"ping"))==first,"id persists on restart despite tmp fifo");});
  std::cout<<"PASS actual_REP_radio_id_startup (serial, generated+restart, unavailable, dangling final, FIFO tmp+restart)\n";
  return 0;
 } catch(const std::exception &e) { std::cerr<<"FAIL "<<e.what()<<"\n";return 1; }
}
