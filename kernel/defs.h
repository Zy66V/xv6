struct buf;
struct context;
struct file;
struct inode;
struct ext2_super_block;
struct ext2_group_desc;
struct ext2_dinode;
struct ext2_fs;
struct ext2_file;
struct ext2_inode_ref;
struct ext2_dirent_info;
struct ext2stat;
struct ext2dirent;
struct ext2cacheinfo;
struct ext2sbinfo;
struct ext2scaninfo;
struct ext2blockscaninfo;
struct ext2repairinfo;
struct ext2treefixinfo;
struct ext2orphanfixinfo;
struct ext2blockfixinfo;
struct ext2detachinfo;
struct pipe;
struct proc;
struct spinlock;
struct sleeplock;
struct stat;
struct superblock;

// bio.c
void            binit(void);
struct buf*     bread(uint, uint);
struct buf*     bread_ext(uint, uint);
void            brelse(struct buf*);
void            bwrite(struct buf*);
void            bwrite_ext(struct buf*);
void            bpin(struct buf*);
void            bunpin(struct buf*);
uint            bcache_hit_count(void);
uint            bcache_miss_count(void);
uint            bcache_recycle_count(void);
uint            bcache_prefetch_hook_count(void);
uint            bcache_delayed_write_hook_count(void);

// console.c
void            consoleinit(void);
void            consoleintr(int);
void            consputc(int);

// exec.c
int             exec(char*, char**);

// ext2.c
void            ext2init(void);
int             ext2_open_image(char*, struct ext2_fs*);
void            ext2_close_image(struct ext2_fs*);
int             ext2_read_super(struct ext2_fs*, struct ext2_super_block*);
int             ext2_read_group_desc(struct ext2_fs*, uint, struct ext2_group_desc*);
struct ext2_inode_ref* ext2_iget(struct ext2_fs*, uint);
int             ext2_ilock(struct ext2_inode_ref*);
void            ext2_iunlock(struct ext2_inode_ref*);
void            ext2_iput(struct ext2_inode_ref*);
uint            ext2_bmap_readonly(struct ext2_inode_ref*, uint);
int             ext2_dir_next(struct ext2_inode_ref*, uint*, struct ext2_dirent_info*);
struct ext2_inode_ref* ext2_dir_lookup(struct ext2_inode_ref*, char*, uint*);
struct ext2_inode_ref* ext2_namei(struct ext2_fs*, char*);
struct ext2_inode_ref* ext2_nameiparent(struct ext2_fs*, char*, char*);
int             ext2_readi(struct ext2_inode_ref*, int, uint64, uint, uint);
void            ext2_stati(struct ext2_inode_ref*, struct ext2stat*);
int             ext2_readdir(struct ext2_inode_ref*, struct ext2dirent*, int);
int             ext2_readdir_from(struct ext2_inode_ref*, struct ext2dirent*, int, uint*);
int             ext2_allocated_inodes_from(struct ext2_fs*, uint*, int, uint*);
int             ext2_writei(struct ext2_inode_ref*, int, uint64, uint, uint);
int             ext2_sync(struct ext2_fs*);
void            ext2_cache_info(struct ext2cacheinfo*);
int             ext2_scan_metadata(struct ext2_fs*, struct ext2scaninfo*);
int             ext2_scan_block_refs(struct ext2_fs*, struct ext2blockscaninfo*);
int             ext2_repair_metadata(struct ext2_fs*, struct ext2repairinfo*);
int             ext2_repair_dirent_filetypes(struct ext2_fs*, struct ext2treefixinfo*);
int             ext2_reclaim_orphan_files(struct ext2_fs*, struct ext2orphanfixinfo*);
int             ext2_repair_block_bitmap(struct ext2_fs*, struct ext2blockfixinfo*);
int             ext2_detach_path(struct ext2_fs*, char*, struct ext2detachinfo*);
int             ext2_set_error_state(struct ext2_fs*, int);
int             ext2_is_path(char*);
int             ext2_fopen(char*, int, struct file*);
void            ext2_fclose(struct file*);
int             ext2_fstat(struct file*, uint64);
int             ext2_fread(struct file*, uint64, int);
int             ext2_fwrite(struct file*, uint64, int);
int             ext2_create_path(struct ext2_fs*, char*, ushort, struct ext2_inode_ref**);
int             ext2_link_path(struct ext2_fs*, char*, char*);
int             ext2_mkdir_path(struct ext2_fs*, char*);
int             ext2_unlink_path(struct ext2_fs*, char*);

// file.c
struct file*    filealloc(void);
void            fileclose(struct file*);
struct file*    filedup(struct file*);
void            fileinit(void);
int             fileread(struct file*, uint64, int n);
int             filestat(struct file*, uint64 addr);
int             filewrite(struct file*, uint64, int n);

// fs.c
void            fsinit(int);
int             dirlink(struct inode*, char*, uint);
struct inode*   dirlookup(struct inode*, char*, uint*);
struct inode*   ialloc(uint, short);
struct inode*   idup(struct inode*);
void            iinit();
void            ilock(struct inode*);
void            iput(struct inode*);
void            iunlock(struct inode*);
void            iunlockput(struct inode*);
void            iupdate(struct inode*);
int             namecmp(const char*, const char*);
struct inode*   namei(char*);
struct inode*   nameiparent(char*, char*);
int             readi(struct inode*, int, uint64, uint, uint);
void            stati(struct inode*, struct stat*);
int             writei(struct inode*, int, uint64, uint, uint);
void            itrunc(struct inode*);

// ramdisk.c
void            ramdiskinit(void);
void            ramdiskintr(void);
void            ramdiskrw(struct buf*);

// kalloc.c
void*           kalloc(void);
void            kfree(void *);
void            kinit(void);
void            kaddref(void *);
int             kgetref(void *);
#ifdef LAB_PGTBL
void*           superalloc(void);
void            superfree(void *);
#endif

// log.c
void            initlog(int, struct superblock*);
void            log_write(struct buf*);
void            begin_op(void);
void            end_op(void);

// pipe.c
int             pipealloc(struct file**, struct file**);
void            pipeclose(struct pipe*, int);
int             piperead(struct pipe*, uint64, int);
int             pipewrite(struct pipe*, uint64, int);

// printf.c
int            printf(char*, ...) __attribute__ ((format (printf, 1, 2)));
void            backtrace(void);
void            panic(char*) __attribute__((noreturn));
void            printfinit(void);

// proc.c
int             cpuid(void);
void            exit(int);
int             fork(void);
int             growproc(int);
void            proc_mapstacks(pagetable_t);
pagetable_t     proc_pagetable(struct proc *);
void            proc_freepagetable(pagetable_t, uint64);
int             kill(int);
int             killed(struct proc*);
void            setkilled(struct proc*);
struct cpu*     mycpu(void);
struct cpu*     getmycpu(void);
struct proc*    myproc();
void            procinit(void);
void            scheduler(void) __attribute__((noreturn));
void            sched(void);
void            sleep(void*, struct spinlock*);
void            userinit(void);
int             wait(uint64);
void            wakeup(void*);
void            yield(void);
int             either_copyout(int user_dst, uint64 dst, void *src, uint64 len);
int             either_copyin(void *dst, int user_src, uint64 src, uint64 len);
void            procdump(void);

// swtch.S
void            swtch(struct context*, struct context*);

// spinlock.c
void            acquire(struct spinlock*);
int             holding(struct spinlock*);
void            initlock(struct spinlock*, char*);
void            release(struct spinlock*);
void            push_off(void);
void            pop_off(void);
int             atomic_read4(int *addr);
#ifdef LAB_LOCK
void            freelock(struct spinlock*);
#endif

// sleeplock.c
void            acquiresleep(struct sleeplock*);
void            releasesleep(struct sleeplock*);
int             holdingsleep(struct sleeplock*);
void            initsleeplock(struct sleeplock*, char*);

// string.c
int             memcmp(const void*, const void*, uint);
void*           memmove(void*, const void*, uint);
void*           memset(void*, int, uint);
char*           safestrcpy(char*, const char*, int);
int             strlen(const char*);
int             strncmp(const char*, const char*, uint);
char*           strncpy(char*, const char*, int);

// syscall.c
void            argint(int, int*);
int             argstr(int, char*, int);
void            argaddr(int, uint64 *);
int             fetchstr(uint64, char*, int);
int             fetchaddr(uint64, uint64*);
void            syscall();
char*           syscallname(int);

// trap.c
extern uint     ticks;
void            trapinit(void);
void            trapinithart(void);
extern struct spinlock tickslock;
void            usertrapret(void);

// uart.c
void            uartinit(void);
void            uartintr(void);
void            uartputc(int);
void            uartputc_sync(int);
int             uartgetc(void);

// vm.c
void            kvminit(void);
void            kvminithart(void);
void            kvmmap(pagetable_t, uint64, uint64, uint64, int);
int             mappages(pagetable_t, uint64, uint64, uint64, int);
pagetable_t     uvmcreate(void);
void            uvmfirst(pagetable_t, uchar *, uint);
uint64          uvmalloc(pagetable_t, uint64, uint64, int);
uint64          uvmdealloc(pagetable_t, uint64, uint64);
int             uvmcopy(pagetable_t, pagetable_t, uint64);
void            uvmfree(pagetable_t, uint64);
void            uvmunmap(pagetable_t, uint64, uint64, int);
void            uvmclear(pagetable_t, uint64);
pte_t *         walk(pagetable_t, uint64, int);
uint64          walkaddr(pagetable_t, uint64);
int             copyout(pagetable_t, uint64, char *, uint64);
int             copyin(pagetable_t, char *, uint64, uint64);
int             copyinstr(pagetable_t, char *, uint64, uint64);
int             cowalloc(pagetable_t, uint64);
#ifdef LAB_PGTBL
void            vmprint(pagetable_t);
pte_t*          pgpte(pagetable_t, uint64);
#endif

// plic.c
void            plicinit(void);
void            plicinithart(void);
int             plic_claim(void);
void            plic_complete(int);

// virtio_disk.c
void            virtio_disk_init(void);
void            virtio_disk_rw(struct buf *, int);
void            virtio_disk_intr(void);

#ifdef LAB_LOCK
// stats.c
void            statsinit(void);

// sprintf.c
int             snprintf(char*, unsigned long, const char*, ...);
#endif

#ifdef LAB_NET
// pci.c
void            pci_init(void);

// e1000.c
void            e1000_init(uint32 *);
void            e1000_intr(void);
int             e1000_transmit(char *, int);

// net.c
void            netinit(void);
void            net_rx(char *buf, int len);
#endif

// number of elements in fixed-size array
#define NELEM(x) (sizeof(x)/sizeof((x)[0]))
