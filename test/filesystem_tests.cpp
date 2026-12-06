// Filesystem regressions: real private files, deterministic syscall-boundary races.
#define RELEASE_FIXTURE_ONLY
#include "test_release.cpp"
#include <sys/wait.h>
#include <dirent.h>
#include <cstdarg>

static bool collide_temp=false, collided=false;
static std::string collision_path;
extern "C" int __real_open(const char*,int,...);
extern "C" int __wrap_open(const char *p,int flags,...) {
 mode_t mode=0;
 if(flags&O_CREAT) {va_list a;va_start(a,flags);mode=va_arg(a,int);va_end(a);}
 if(collide_temp&&!collided&&(flags&O_CREAT)) {
  collided=true;collision_path=p;
  if(mkfifo(p,0600)!=0) abort();
  check((flags&O_EXCL)!=0&&mode==0600,"temporary create must be exclusive with mode 0600");
 }
 return flags&O_CREAT?__real_open(p,flags,mode):__real_open(p,flags);
}
static bool fail_dir_sync=false, fail_file_sync=false, fail_write=false, fail_publish=false;
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
 struct stat st;check(fstat(fd,&st)==0,"fsync fstat");
 if((S_ISDIR(st.st_mode)&&fail_dir_sync)||(S_ISREG(st.st_mode)&&fail_file_sync)) {errno=EIO;return -1;}
 return __real_fsync(fd);
}
extern "C" ssize_t __real_write(int,const void*,size_t);
extern "C" ssize_t __wrap_write(int fd,const void *b,size_t n) {
 if(fail_write) {errno=ENOSPC;return -1;}return __real_write(fd,b,n);
}
static std::string race_path, race_kind;
static bool raced=false;
static void interleave() {
 if(race_path.empty()||raced) return;
 raced=true;
 if(race_kind=="symlink") {
  if(symlink("absent-target",race_path.c_str())!=0) abort();
 } else {
  int fd=open(race_path.c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
  if(fd<0||write(fd,"RACE-WINNER\n",12)!=12||close(fd)!=0) abort();
 }
}
extern "C" int __real_rename(const char*,const char*);
extern "C" int __wrap_rename(const char *a,const char *b) { interleave();return __real_rename(a,b); }
extern "C" int __real_link(const char*,const char*);
extern "C" int __wrap_link(const char *a,const char *b) {
 interleave();if(fail_publish) {errno=EIO;return -1;}return __real_link(a,b);
}

static std::string fixture() {
 const char *t=getenv("TMPDIR");check(t&&*t,"TMPDIR required");
 std::string pat=std::string(t)+"/fs-id.XXXXXX";
 std::vector<char> b(pat.begin(),pat.end());b.push_back(0);
 check(mkdtemp(b.data())!=nullptr,"mkdtemp");return b.data();
}
static unsigned entries(const std::string &d) {
 DIR *dir=opendir(d.c_str());check(dir!=nullptr,"opendir");unsigned n=0;
 while(dirent *e=readdir(dir)) if(strcmp(e->d_name,".")&&strcmp(e->d_name,"..")) ++n;
 closedir(dir);return n;
}
static std::string read_file(const std::string &p) {
 std::string raw;check(read_small_file(p,raw),"file exists");return raw;
}
static void symlink_unchanged(const std::string &p) {
 struct stat st;check(lstat(p.c_str(),&st)==0&&S_ISLNK(st.st_mode),"final symlink must remain untouched");
 char b[64];ssize_t n=readlink(p.c_str(),b,sizeof b);
 check(n==13&&std::string(b,n)=="absent-target","symlink target unchanged");
}
int main(int argc,char **argv) { try {
 check(argc==2,"test name required");std::string test=argv[1],d=fixture(),p=d+"/radio-id";
 if(test=="dangling_final_symlink") {
  check(symlink("absent-target",p.c_str())==0,"symlink fixture");
  g_radio_id=load_radio_id(d+"/serial",p);
  symlink_unchanged(p);check(g_radio_id.empty(),"dangling final symlink must omit identity");
  send_ping(nullptr);check(reply.find("\"radio_id\":\"")==std::string::npos,"ping must omit unavailable identity");
  check(entries(d)==1,"no own temp files remain");
 } else if(test=="publish_race_symlink"||test=="publish_race_regular") {
  race_path=p;race_kind=test=="publish_race_symlink"?"symlink":"regular";
  std::string id=load_radio_id(d+"/serial",p);check(raced,"publish interleaving executed");
  if(race_kind=="symlink") {symlink_unchanged(p);check(id.empty(),"raced invalid final must omit identity");}
  else {check(read_file(p)=="RACE-WINNER\n","publish must not clobber another creator");check(id=="RACE-WINNER","reread winning identity");}
  check(entries(d)==1,"no own temp files after collision");
 } else if(test=="fixed_tmp_fifo"||test=="fixed_tmp_symlink"||test=="fixed_tmp_regular"||test=="fixed_tmp_directory") {
  std::string tmp=p+".tmp",target=d+"/unrelated";
  int fd=open(target.c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
  check(fd>=0&&write(fd,"UNCHANGED",9)==9&&close(fd)==0,"unrelated file fixture");
  if(test=="fixed_tmp_fifo") check(mkfifo(tmp.c_str(),0600)==0,"tmp fifo fixture");
  else if(test=="fixed_tmp_symlink") check(symlink(target.c_str(),tmp.c_str())==0,"tmp symlink fixture");
  else if(test=="fixed_tmp_directory") check(mkdir(tmp.c_str(),0700)==0,"tmp directory fixture");
  else check(link(target.c_str(),tmp.c_str())==0,"tmp regular hardlink fixture");
  struct stat before,after;check(lstat(tmp.c_str(),&before)==0,"tmp lstat before");
  std::string id=load_radio_id(d+"/serial",p);
  check(id.size()==32&&read_file(p)==id+"\n","unexpected fixed .tmp must not prevent identity creation");
  check(lstat(tmp.c_str(),&after)==0&&before.st_dev==after.st_dev&&before.st_ino==after.st_ino&&before.st_mode==after.st_mode,"unowned tmp must remain untouched");
  check(read_file(target)=="UNCHANGED"&&entries(d)==3,"unrelated files unchanged; own temp cleaned");
 } else if(test=="exclusive_temp_collision") {
  collide_temp=true;
  check(load_radio_id(d+"/serial",p).empty(),"exclusive temp collision must fail closed");
  check(collided,"create collision injected");struct stat st;
  check(lstat(collision_path.c_str(),&st)==0&&S_ISFIFO(st.st_mode),"colliding unowned entry must not be removed");
  check(lstat(p.c_str(),&st)!=0&&errno==ENOENT&&entries(d)==1,"collision must leave no identity or owned temps");
 } else if(test=="directory_fsync_error") {
  fail_dir_sync=true;g_radio_id=load_radio_id(d+"/serial",p);
  check(g_radio_id.empty(),"directory fsync error must report unavailable identity");
  check(read_file(p).size()==33&&entries(d)==1,"published complete file retained; own temp cleaned");
  send_ping(nullptr);check(reply.find("\"radio_id\":\"")==std::string::npos,"durability failure must omit identity");
  fail_dir_sync=false;check(load_radio_id(d+"/serial",p)+"\n"==read_file(p),"restart reuses retained file");
 } else if(test=="file_fsync_cleanup"||test=="write_failure_cleanup"||test=="publish_failure_cleanup") {
  fail_file_sync=test=="file_fsync_cleanup";fail_write=test=="write_failure_cleanup";fail_publish=test=="publish_failure_cleanup";
  check(load_radio_id(d+"/serial",p).empty(),"I/O failure must omit identity");
  check(entries(d)==0,"I/O failure must clean own temp without publishing");
 } else if(test=="concurrent_creators") {
  int barrier[2];check(pipe(barrier)==0,"pipe");std::vector<pid_t> children;
  for(int i=0;i<8;++i) {
   pid_t child=fork();check(child>=0,"fork");
   if(child==0) {
    close(barrier[1]);char b;check(read(barrier[0],&b,1)==1,"barrier");close(barrier[0]);
    std::string id=load_radio_id(d+"/serial",p);
    _exit(id.size()==32&&read_file(p)==id+"\n"?0:1);
   }
   children.push_back(child);
  }
  close(barrier[0]);check(write(barrier[1],"12345678",8)==8,"release creators");close(barrier[1]);
  for(pid_t child:children) {int status;check(waitpid(child,&status,0)==child&&WIFEXITED(status)&&WEXITSTATUS(status)==0,"creators must agree on one persisted id");}
  check(entries(d)==1&&read_file(p).size()==33,"concurrent creator cleanup");
 } else if(test=="regular_final_symlink") {
  std::string target=d+"/target";int fd=open(target.c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
  check(fd>=0&&write(fd,"VALID-TARGET\n",13)==13&&close(fd)==0&&symlink(target.c_str(),p.c_str())==0,"regular symlink fixture");
  check(load_radio_id(d+"/serial",p).empty(),"even a valid symlink target must be rejected");
  struct stat st;check(lstat(p.c_str(),&st)==0&&S_ISLNK(st.st_mode)&&read_file(target)=="VALID-TARGET\n"&&entries(d)==2,"regular final symlink unchanged");
 } else throw std::runtime_error("unknown filesystem test");
 std::cout<<"PASS "<<test<<"\n";return 0;
 } catch(const std::exception &e) {std::cerr<<"FAIL "<<e.what()<<"\n";return 1;}
}
