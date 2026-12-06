#define main daemon_main
#include "services/pluto_ctld.cpp"
#undef main
#include <iostream>
#include <stdexcept>
#include <vector>
static std::string reply, receiver="tcp://192.168.2.200:5563", tx_json="{\"running\":false}", stream_override;
static bool live=false, tx_live=false;
static int stops=0, starts=0, tx_status_reads=0;
#ifndef RELEASE_REAL_ZMQ
extern "C" int zmq_send(void *,const void *s,size_t n,int) { reply.assign((const char*)s,n); return (int)n; }
#endif
extern "C" long long capture_block_cap() { return 0; }
extern "C" void capture_release(capture_result_t*) {}
extern "C" int capture_run(const capture_req_t*,capture_result_t *r) { memset(r,0,sizeof *r);return -1; }
extern "C" void capture_tdd_status(char *s,size_t n) { snprintf(s,n,"{}"); }
extern "C" int tx_loaded() { return tx_live; }
extern "C" int tx_start(char*,size_t) { tx_live=true;tx_json="{\"running\":true}";return 0; }
extern "C" int tx_stop(char*s,size_t n) { tx_live=false;tx_json="{\"running\":false}";tx_status(s,n);return 0; }
extern "C" int tx_load(const tx_req_t*,const void*,size_t,char*,size_t) { return 0; }
extern "C" int stream_running() { return live; }
extern "C" long long tx_rate() { return 0; }
extern "C" int tx_start_info(uint32_t*,int*,uint64_t*,uint64_t*,unsigned*) { return tx_live; }
extern "C" void tx_status(char *s,size_t n) { ++tx_status_reads; snprintf(s,n,"%s",tx_json.c_str()); }
extern "C" int stream_start(void*,const stream_req_t *r,char*,size_t) { if(live) return -1; receiver=r->connect;live=true;++starts; return 0; }
extern "C" void stream_status(char *s,size_t n) {
 if(!stream_override.empty()) { snprintf(s,n,"%s",stream_override.c_str());return; }
 snprintf(s,n,"{\"state\":\"%s\",\"connect\":\"%s\",\"sample_rate_hz\":1000000,\"center_freq_hz\":100000000,\"channels\":1,\"block_samples\":100000,\"blocks_queued\":8,\"ticks_per_sample\":2,\"epoch\":1,\"epochs\":1,\"epoch_t0_s\":1234,\"blocks\":3,\"seconds\":0.3,\"MBps\":4.0,\"lag_ms\":0.0,\"max_lag_ms\":0.0,\"xo_locked_at_start\":true,\"ensm_was\":\"fdd\",\"ended\":{\"overflow\":0,\"lag\":0,\"send\":0,\"refill\":0,\"arm\":0,\"no_edge\":0},\"error\":\"\"}",live?"streaming":"idle",receiver.c_str());
}
extern "C" int stream_stop(char*s,size_t n) { ++stops;bool was=live;live=false;stream_status(s,n);return was?0:-1; }
static void check(bool c,const char *m) { if(!c) throw std::runtime_error(std::string(m)+" reply="+reply); }
static void call(const std::string&op,const std::string&body="{}") { reply.clear();handle_stream(nullptr,nullptr,op,body); }
static std::string start() { call("stream_start","{\"connect\":\""+receiver+"\",\"freq_hz\":100000000,\"sample_rate_hz\":1000000}"); check(reply.find("\"ok\":true")!=std::string::npos,"start failed");return jstr(reply,"stream_generation"); }
static std::string request(const std::string &token) { return "{\"op\":\"stream_release\",\"connect\":\""+receiver+"\",\"generation\":\""+token+"\"}"; }
#ifndef RELEASE_FIXTURE_ONLY
// radio_id fixtures: real files in a private temp dir (TMPDIR), no /mnt/jffs2 access.
#include <sys/stat.h>
#include <dirent.h>
static std::string temp_dir() {
 const char *t=getenv("TMPDIR");std::string pat=std::string(t&&*t?t:"/tmp")+"/radio-id-test.XXXXXX";
 std::vector<char> b(pat.begin(),pat.end());b.push_back(0);
 if(!mkdtemp(b.data())) throw std::runtime_error("mkdtemp");
 return b.data();
}
static void put_file(const std::string &path,const std::string &data) {
 FILE *f=fopen(path.c_str(),"wb");if(!f) throw std::runtime_error("fixture write "+path);
 if(fwrite(data.data(),1,data.size(),f)!=data.size()) throw std::runtime_error("fixture short write");
 fclose(f);
}
static bool exists(const std::string &path) { struct stat st;return lstat(path.c_str(),&st)==0; }
static std::string slurp(const std::string &path) {
 FILE *f=fopen(path.c_str(),"rb");if(!f) return "<missing>";
 std::string o;char b[256];size_t n;while((n=fread(b,1,sizeof b,f))>0) o.append(b,n);
 fclose(f);return o;
}
static std::vector<std::string> list_dir(const std::string &path) {
 std::vector<std::string> o;DIR *d=opendir(path.c_str());if(!d) return o;
 while(struct dirent *e=readdir(d)) if(strcmp(e->d_name,".")&&strcmp(e->d_name,"..")) o.push_back(e->d_name);
 closedir(d);return o;
}
static bool hex128(const std::string &s) { return s.size()==32&&s.find_first_not_of("0123456789abcdef")==std::string::npos; }
#endif
#ifndef RELEASE_FIXTURE_ONLY
int main(int argc,char**argv) { try {
 std::string test=argc>1?argv[1]:"matching";
 if(test=="matching") { std::string token=start(); call("stream_release",request(token));check(stops==1&&!live,"matching release must stop once");check(reply.find("\"ok\":true")!=std::string::npos,"release must succeed"); }
 else if(test=="missing_tx_status") { std::string token=start();tx_json="{}";call("stream_release",request(token));check(stops==0&&live,"missing TX running must fail closed"); }
 else if(test=="malformed_tx_status") { std::string token=start();tx_json="{\"running\":falsejunk}";call("stream_release",request(token));check(stops==0&&live,"malformed TX status must fail closed"); }
 else if(test=="malformed_args") { std::string token=start();std::string body=request(token);body.pop_back();call("stream_release",body);check(stops==0&&live,"truncated release request must fail closed"); }
 else if(test=="dechirp") { std::string token=start();char st[1024];stream_status(st,sizeof st);stream_override=st;stream_override.pop_back();stream_override+=",\"dechirp\":true}";call("stream_release",request(token));check(stops==0&&live,"dechirp must fail closed"); }
 else if(test=="tx_running") { std::string token=start();tx_live=true;tx_json="{\"running\":true}";call("stream_release",request(token));check(stops==0&&live,"running TX must refuse release");check(tx_status_reads==0,"TX refusal must not clear hardware underflow status"); }
 else if(test=="error_envelopes") { std::string token=start();call("stream_start","{}");check(jstr(reply,"stream_generation")==token,"failed start must expose unchanged generation");call("stream_release","{}");check(jstr(reply,"stream_generation")==token,"failed release must expose generation"); }
 else if(test=="capability") {send_ping(nullptr);check(reply.find("\"stream_release\"")!=std::string::npos,"ping must advertise atomic release"); }
 else if(test=="invalid_op") {std::string token=start();std::string body=request(token);body.replace(body.find("stream_release"),14,"stream_stop");call("stream_release",body);check(stops==0&&live,"release must require explicit matching top-level op"); }
 else if(test=="wrong_receiver") {
  std::string token=start(),body=request(token);body.replace(body.find(receiver),receiver.size(),"tcp://192.168.2.201:5563");
  call("stream_release",body);check(stops==0&&live&&starts==1,"foreign receiver must survive");check(jstr(reply,"stream_generation")==token,"refusal token");
 }
 else if(test=="stale_generation") {
  std::string old=start();call("stream_stop");std::string current=start();check(old!=current,"same receiver restart needs fresh generation");
  call("stream_release",request(old));check(stops==1&&live,"stale token must not stop replacement");
  call("stream_start","{\"connect\":\""+receiver+"\",\"freq_hz\":100000000,\"sample_rate_hz\":1000000}");
  check(jstr(reply,"stream_generation")==current,"failed start must not rotate generation");
  call("stream_release",request(current));check(stops==2&&!live,"replacement owner may release");
 }
 else if(test=="malformed_arg_matrix") {
  std::string token=start(),good=request(token);
  const std::string bodies[]={"{}","stream_release",good+"junk",good+"{}",
   "{\"op\":\"stream_release\",\"connect\":42,\"generation\":\""+token+"\"}",
   "{\"op\":\"stream_release\",\"connect\":\""+receiver+"\",\"generation\":null}",
   "{\"op\":\"stream_release\",\"connect\":\""+receiver+"\",\"generation\":\"\"}",
   "{\"op\":\"stream_release\",\"connect\":\"\",\"generation\":\""+token+"\"}",
   "{\"op\":\"stream_release\",\"connect\":\""+receiver+"\",\"generation\":\""+token+"\",\"generation\":\""+token+"\"}",
   "{\"op\":\"stream_release\",\"connect\":\""+receiver+"\",\"generation\":{\"generation\":\""+token+"\"}}",
   "{\"op\":\"stream_release\",\"connect\":\""+receiver+"\",\"generation\":\""+token+"\",\"force\":true}"};
  for(const std::string&body:bodies) {call("stream_release",body);check(stops==0&&live&&starts==1,"malformed args must preserve owner");check(jstr(reply,"stream_generation")==token,"malformed envelope");}
  std::cout<<"subcases="<<sizeof bodies/sizeof bodies[0]<<" ";
 }
 else if(test=="tx_status_matrix") {
  std::string token=start();
  const char*statuses[]={"", "{}", "{", "{\"running\":true}", "{\"running\":null}", "{\"running\":0}", "{\"running\":\"false\"}", "{\"running\":falsejunk}", "{\"nested\":{\"running\":false}}", "{\"running\":false,\"running\":false}", "{\"running\":false}junk", "{\"running\":false,}"};
  for(const char *s:statuses) {tx_json=s;call("stream_release",request(token));check(stops==0&&live,"unsupported TX status must preserve stream");check(jstr(reply,"stream_generation")==token,"TX refusal token");}
  std::cout<<"subcases="<<sizeof statuses/sizeof statuses[0]<<" ";
 }
 else if(test=="stream_status_matrix") {
  std::string token=start();char st[1024];stream_status(st,sizeof st);std::string plain=st;
  const std::string statuses[]={"", "{}", "{\"state\":\"streaming\",\"connect\":\""+receiver+"\"}", plain.substr(0,plain.size()-1),
   plain.substr(0,plain.size()-1)+",\"dechirp\":true}", plain.substr(0,plain.size()-1)+",\"dechirp\":null}",
   plain.substr(0,plain.size()-1)+",\"dechirp\":\"false\"}", plain.substr(0,plain.size()-1)+",\"mode\":\"dechirp\"}",
   plain.substr(0,plain.size()-1)+",\"unknown_future_mode\":false}"};
  for(const std::string&s:statuses) {stream_override=s.empty()?" ":s;call("stream_release",request(token));check(stops==0&&live,"unknown/not-plain RX status must preserve owner");}
  stream_override=plain.substr(0,plain.size()-1)+",\"dechirp\":false}";call("stream_release",request(token));check(stops==1&&!live,"explicit dechirp false allowed for known plain schema");
  std::cout<<"refusal_subcases="<<sizeof statuses/sizeof statuses[0]<<" ";
 }
 else if(test=="envelope_matrix") {
  call("stream_status");check(reply.find("\"stream_generation\":\"\"")!=std::string::npos,"idle status string token");
  call("stream_stop");check(reply.find("\"stream_generation\":\"\"")!=std::string::npos,"idle stop string token");
  std::string token=start();check(token.size()==32&&token.find_first_not_of("0123456789abcdef")==std::string::npos,"128-bit generation format");
  call("stream_status");check(jstr(reply,"stream_generation")==token,"status generation");
  call("stream_stop");check(jstr(reply,"stream_generation")==token,"stop generation");
  call("stream_release",request(token));check(stops==2,"stopped release must not call stop again");check(jstr(reply,"stream_generation")==token,"idle release generation");
 }
 else if(test=="radio_id_serial") {
  std::string d=temp_dir();put_file(d+"/serial.txt"," \tABCDEF0123456789\r\n");
  g_radio_id=load_radio_id(d+"/serial.txt",d+"/dsn-control/radio-id");
  check(g_radio_id=="ABCDEF0123456789","serial.txt must be trimmed and used");
  check(!exists(d+"/dsn-control"),"a valid serial must not create a generated id");
  send_ping(nullptr);check(reply.find(",\"radio_id\":\"ABCDEF0123456789\"")!=std::string::npos,"ping must carry radio_id");
 }
 else if(test=="ping_shape") {
  const std::string caps="\"caps\":[\"held_arm\",\"zero_copy\",\"start_check\",\"stream\",\"tx\",\"tdd_status\",\"stream_release\",\"radio_id\"]";
  const std::string head="{\"pong\":true,\"api\":\"dsn.pluto_zmq.ctl/1\",\"schema\":\"dsn.health/1\",\"t_unix\":";
  for(int with_id=0;with_id<2;++with_id) {
   g_radio_id=with_id?"RID-1":"";send_ping(nullptr);
   size_t t=reply.find(",",head.size());check(reply.compare(0,head.size(),head)==0&&t!=std::string::npos,"ping head unchanged");
   std::string tail=reply.substr(t);
   std::string want=","+caps+",\"max_block_size\":0"+(with_id?",\"radio_id\":\"RID-1\"":"")+"}";
   check(tail==want,with_id?"ping with id: radio_id last, cap advertised":"ping without id: no radio_id field, cap advertised");
  }
 }
 else if(test=="ping_escape") {
  g_radio_id=std::string("a\"b\\c\x01");send_ping(nullptr);
  check(reply.find(",\"radio_id\":\"a\\\"b\\\\c\\u0001\"}")!=std::string::npos,"radio_id must be JSON-escaped");
 }
 else if(test=="radio_id_create") {
  std::string d=temp_dir(),id_path=d+"/dsn-control/radio-id";
  g_radio_id=load_radio_id(d+"/serial.txt",id_path);
  check(hex128(g_radio_id),"missing serial.txt must yield a generated 128-bit lowercase hex id");
  check(slurp(id_path)==g_radio_id+"\n","generated id must be persisted");
  std::vector<std::string> names=list_dir(d+"/dsn-control");check(names.size()==1&&names[0]=="radio-id","no temp file may remain");
  struct stat st;check(stat(id_path.c_str(),&st)==0&&(st.st_mode&0777)==0644,"radio-id mode 0644");
  check(!exists(d+"/serial.txt"),"serial.txt must never be created");
  send_ping(nullptr);check(reply.find(",\"radio_id\":\""+g_radio_id+"\"}")!=std::string::npos,"ping carries generated id");
  std::cout<<"ID "<<g_radio_id<<" ";
 }
 else if(test=="radio_id_persist") {
  std::string d=temp_dir(),id_path=d+"/dsn-control/radio-id";
  std::string first=load_radio_id(d+"/serial.txt",id_path),second=load_radio_id(d+"/serial.txt",id_path);
  check(hex128(first)&&second==first,"a created id must be reused across daemon restarts");
  std::string e=temp_dir();check(mkdir((e+"/dsn-control").c_str(),0755)==0,"fixture mkdir");
  const std::string kept="0123456789abcdef0123456789abcdef\n";put_file(e+"/dsn-control/radio-id",kept);
  check(load_radio_id(e+"/serial.txt",e+"/dsn-control/radio-id")=="0123456789abcdef0123456789abcdef","existing radio-id must be read, not replaced");
  check(slurp(e+"/dsn-control/radio-id")==kept&&list_dir(e+"/dsn-control").size()==1,"existing radio-id untouched");
 }
 else if(test=="serial_invalid_matrix") {
  const std::string bad[]={"","  \r\n\t ",std::string(65,'A'),"AB\"CD","AB\\CD","AB\x01""CD","AB\x7f""CD","AB\x80""CD",
   std::string("AB\0CD",5),"AB\nCD","AB\tCD","X"+std::string(4095,' ')+"Y",std::string(5000,'A')};
  for(const std::string &b:bad) {
   std::string d=temp_dir();put_file(d+"/serial.txt",b);
   std::string id=load_radio_id(d+"/serial.txt",d+"/dsn-control/radio-id");
   check(hex128(id),"invalid serial.txt must fall back to the generated id");
   check(slurp(d+"/dsn-control/radio-id")==id+"\n"&&slurp(d+"/serial.txt")==b,"fallback persisted; serial untouched");
  }
  std::cout<<"subcases="<<sizeof bad/sizeof bad[0]<<" ";
 }
 else if(test=="serial_valid_bounds") {
  std::string max64;for(int i=0;i<64;++i) max64+=(char)(0x21+(i*7)%94);
  for(size_t i=0;i<max64.size();++i) if(max64[i]=='"'||max64[i]=='\\') max64[i]='Q';
  const std::string good[][2]={{"Z","Z"},{max64+"\n",max64},{"\n\n  A B-c_9/{}'<>  \n","A B-c_9/{}'<>"},{"104473ce010b0012ff3a00185a10f8b6","104473ce010b0012ff3a00185a10f8b6"}};
  for(const auto &g:good) {
   std::string d=temp_dir();put_file(d+"/serial.txt",g[0]);
   check(load_radio_id(d+"/serial.txt",d+"/dsn-control/radio-id")==g[1],"valid serial.txt (1..64 printable) must be used");
   check(!exists(d+"/dsn-control"),"valid serial must not create radio-id");
  }
  std::cout<<"subcases="<<sizeof good/sizeof good[0]<<" ";
 }
 else if(test=="radio_id_unavailable") {
  std::string d=temp_dir();
  check(load_radio_id(d+"/serial.txt",d+"/nojffs/dsn-control/radio-id")=="","missing storage must omit radio_id");
  check(!exists(d+"/nojffs"),"must not create the storage mount point");
  put_file(d+"/dsn-control","not a directory");
  check(load_radio_id(d+"/serial.txt",d+"/dsn-control/radio-id")=="","unusable dsn-control must omit radio_id");
  std::string e=temp_dir();check(mkdir((e+"/dsn-control").c_str(),0755)==0&&mkdir((e+"/dsn-control/radio-id.tmp").c_str(),0755)==0,"fixture");
  check(hex128(load_radio_id(e+"/serial.txt",e+"/dsn-control/radio-id")),"unrelated legacy temp directory must not prevent identity creation");
  check(exists(e+"/dsn-control/radio-id.tmp")&&list_dir(e+"/dsn-control").size()==2,"unowned temp directory must remain untouched");
  g_radio_id="";send_ping(nullptr);check(reply.find("\"radio_id\":\"")==std::string::npos,"ping without identity omits radio_id");
 }
 else if(test=="radio_id_corrupt") {
  const std::string bad[]={"","\n","ab\"cd\n","ab\\cd","ab\x01""cd",std::string(65,'a'),std::string(5000,'a')};
  for(const std::string &b:bad) {
   std::string d=temp_dir();check(mkdir((d+"/dsn-control").c_str(),0755)==0,"fixture");put_file(d+"/dsn-control/radio-id",b);
   check(load_radio_id(d+"/serial.txt",d+"/dsn-control/radio-id")=="","unusable existing radio-id must omit radio_id");
   check(slurp(d+"/dsn-control/radio-id")==b&&list_dir(d+"/dsn-control").size()==1,"existing radio-id must never be replaced");
  }
  std::cout<<"subcases="<<sizeof bad/sizeof bad[0]<<" ";
 }
 else if(test=="radio_id_special_files") {
  std::string d=temp_dir();check(mkfifo((d+"/serial.txt").c_str(),0644)==0,"fixture fifo");
  check(hex128(load_radio_id(d+"/serial.txt",d+"/dsn-control/radio-id")),"non-regular serial.txt must not block and must fall back");
  std::string e=temp_dir();check(mkdir((e+"/dsn-control").c_str(),0755)==0&&mkfifo((e+"/dsn-control/radio-id").c_str(),0644)==0,"fixture");
  check(load_radio_id(e+"/serial.txt",e+"/dsn-control/radio-id")=="","non-regular radio-id must not block and must omit");
  struct stat st;check(lstat((e+"/dsn-control/radio-id").c_str(),&st)==0&&S_ISFIFO(st.st_mode)&&list_dir(e+"/dsn-control").size()==1,"non-regular radio-id must not be replaced");
  std::string f=temp_dir();check(mkdir((f+"/dsn-control").c_str(),0755)==0&&mkdir((f+"/dsn-control/radio-id").c_str(),0755)==0,"fixture");
  check(load_radio_id(f+"/serial.txt",f+"/dsn-control/radio-id")=="","directory radio-id must omit");
 }
 else if(test=="token") { std::string token=start();std::cout<<"TOKEN "<<token<<"\n"; }
 else throw std::runtime_error("unknown test");
 std::cout<<"PASS "<<test<<"\n";return 0;
 } catch(const std::exception&e) { std::cerr<<"FAIL "<<e.what()<<"\n";return 1; } }
#endif
