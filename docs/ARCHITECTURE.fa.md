# ARCHITECTURE — معماری TavrixOS و نقشه‌ی راه زیرسیستم‌ها

## ۱. معماری کلی

```
BIOS POST
   │
   ▼
stage1.asm (512B, 16-bit)          ← تشخیص رسانه (int 13h AH=48h): HDD → لود stage2
   │                                  از LBA 1؛ CD → stage2 از قبل توسط El Torito در 0x7E00
   │  DL = شماره درایو بوت
   ▼
stage2.asm (4KiB, 16-bit → 64-bit) ← E820، query درایو، نوشتن bootinfo@0x7000
   │                                  unreal mode + لود کرنل به 0x100000
   │                                  جدول صفحات (identity 0..8MB + پنجره -2GiB)
   │                                  cli → PE → PAE → LME → PG → far jmp 0x08
   ▼
lm_entry (64-bit) ──► jmp 0xFFFFFFFF80100000  (فقط RDI = bootinfo)
   │
   ▼
kernel _start (arch/x86-64/entry.asm)   ← از اینجا بوت‌لودر هیچ نقشی ندارد
   │  صفرکردن .bss، ست‌کردن kernel stack
   ▼
kmain(bootinfo)  →  console_init، cpu_init، gdt_init، idt_init،
                    interrupts_init، pmm_init، scheduler_start، tests_run
```

### استقلال کرنل از بوت‌لودر (اصل طراحی)

قرارداد handoff یک ساختار ثابت است: `bootinfo_t` در آدرس فیزیکی 0x7000 با فیلدهای magic/kernel_size/kernel_phys/media_type/block_size/memmap_count/memmap_addr. کرنل GDT، IDT، TSS و PIC را از نو می‌سازد و هیچ فرضی درباره‌ی بوت‌لودر ندارد — جایگزینی stage1/stage2 با هر بوت‌لودر دیگری فقط یعنی پرکردن همین bootinfo.

### چرا دو stage؟ (تمرین‌شده در بوت)

- **stage1 فقط ۱۶بیتی** است چون در همان لحظه‌ی بوت، CPU در محیط legacy 16-bit است و ۵۱۲ بایت بیشتر جا ندارد؛ وظیفه‌اش فقط یک چیز است: لود stage2.
- **stage2** با 16-bit شروع می‌کند چون هنوز باید از سرویس‌های BIOS استفاده کند (E820 = int 15h، خواندن دیسک = int 13h). بعد از جمع‌کردن اطلاعات، به 64-bit گذار می‌کند. یعنی عملاً: 16-bit برای «سختی‌افزار بوت کردن»، 64-bit برای «دادن به کرنل».

### نقشه‌ی دیسک: جدایی کامل ناحیه‌ی بوت از ناحیه‌ی کرنل

برای اطمینان کامل از اینکه کرنل هرگز با ساختارهای بوت/BIOS تداخل نمی‌کند، لِی‌اوت دیسک قرارداد ثابت دارد: همه‌ی LBAهای پایین مال ناحیه‌ی بوت‌لودر/BIOS هستند و تصویر کرنل از LBA 0x10000 (بایت 32MiB) شروع می‌شود. stage2 کرنل را فقط با خواندن‌های برشی 64KiB از همین آفست ثابت می‌خواند، پس هیچ مسیر کدی وجود ندارد که به سکتورهای پایین دست بزند.

| ناحیه | LBA (هارد، سکتور 512B) | محتوا |
|---|---|---|
| بوت | 0 | stage1 / MBR (512 بایت) |
| بوت | 1..8 | stage2 (4KiB) |
| بوت رزرو | 9..0xFFFF | ناحیه‌ی سازگاری بوت‌لودر/BIOS — هرگز خوانده/نوشته نمی‌شود (ماژول‌های بوت آینده، mirror پشتیبان stage2، یا یک لایه‌ی GRUB/GPT اگر روزی اضافه شود، همه همین‌جا می‌مانند) |
| کرنل | 0x10000.. | تصویر kernel.bin (بایت 32MiB)؛ فضای بعد از آن آزاد است |

- روی رسانه‌ی CD همین بایت‌آفست 32MiB با block size زنده‌ی BIOS (2048) به LBA 16384 ترجمه می‌شود — stage2 آفست را بر حسب بایت نگه می‌دارد و خودش بر block size تقسیم می‌کند.
- فیلد LBA در Disk Address Packet مربوط به int 13h AH=42h شصت‌وچهاربیتی است، اما ناحیه‌ی کرنل (شروع 32MiB، حجم < 2GiB) همیشه زیر سکتور 2^32 تمام می‌شود؛ پس cur_lba سی‌ودوبیتی هرگز سرریز نمی‌کند و dword بالای LBA صفر می‌ماند. رابط ATA امروز 48-bit LBA است (سقف 2^48 سکتور = 128PiB)؛ «LBA64» به‌عنوان استاندارد درایو وجود ندارد و این آفست از هر دو مرز فاصله‌ی امن دارد.
- تصویر هارد ثابت 64MiB ساخته می‌شود تا آخرین خواندن برشی از انتهای دیسک BIOS-visible عبور نکند، و `scripts/verify_layout.py` چهارده چک این قرارداد (امضا، مرز ناحیه‌ها، مقایسه‌ی بایتی کرنل، صفر بودن ناحیه‌ی رزرو و gapهای ISO) را بعد از هر بیلد راستی‌آزمایی می‌کند.
- ناحیه‌ی بوت CD از قواعد ISO9660 پیروی می‌کند: System Area (LBA 0..15)، توصیف‌گرهای حجم 16..18، کاتالوگ El Torito در 19، جداول مسیر 20/21، دایرکتوری ریشه 22 و بلاک لودر (stage1+stage2 پیوسته) از LBA 24؛ stage2 روی CD نیاز به خواندن مجدد ندارد چون کل بلاک را BIOS بارگذاری کرده است.

## ۲. ماژول‌های موجود و وضعیت

| ماژول | محتوا | وضعیت |
|---|---|---|
| boot | stage1/stage2 + VBE 800×600 + mkimage (img/iso) + verify_layout | بوت کامل تا دسکتاپ گرافیکی روی HDD و CD سبز |
| arch/x86-64 | entry، gdt/idt/isr asm، context switch، ap_trampoline | کامل؛ SMP AP ها با trampoline بیدار می‌شوند |
| gdt/idt | سگمنت‌های یوزر + TSS، گیت‌های وقفه، isr_stub_table | کامل |
| memory | pmm bitmap + vmm recursive + heap + slab | کامل + تست‌های کرنل |
| scheduler/threads/process/session | fair-share vruntime/weight، TCB/PCB، جدول session/group | کامل + تست fair-share و process tables |
| time/timer | RTC + PIT 1000Hz + LAPIC timer کالیبره + timer_add_periodic | کامل + تست rtc/unix |
| io/cpu | سریال COM1، VGA متنی، کیبورد IRQ1، ماوس PS/2 IRQ12، CPUID | کامل + تست پارس پکت ماوس |
| acpi/apic | RSDP/RSDT/MADT، مهاجرت PIC→LAPIC/IOAPIC با تأیید، SMP INIT/SIPI | کامل + تست smp ap bring-up |
| crypto | sha256/512، hmac، ed25519 (RFC8032)، crc32، salt/hash/sigverify | کامل + تست کرنل |
| ipc | pmitc pack/messenger/ack/track + uuid v4 | کامل + تست end-to-end و integrity |
| ui | اسپلش + دسکتاپ + شل (ui.c)، رندر LFB + مکان‌نما (ui_gfx.c)، فونت 8×16 | کامل؛ شل با status/ticks/uptime/uuid/sha256/echo/mem/mouse/guess/clear |
| tests | ۱۷ تست در دو فاز + verdict grep-پسند | 17/17 روی smp1، 16+1skip روی smp4 |

## ۳. نقشه‌ی راه زیرسیستم‌های بعدی (طبق درخواست)

### sync — همگام‌سازی درون‌هسته‌ای
- `sync/spinlock`: قفل تست-و-ست با `lock cmpxchg`/`xchg`، برای CPU-count کم و نگه‌داری خیلی کوتاه؛ با `pause` (0xF390) در spin loop.
- `sync/mutex`: spinlock + صف خواب (به scheduler وصل می‌شود)؛ مالکیت‌دار با تشخیص deadlock ساده.
- `sync/semaphore`: شمارنده‌ی اتمیک + صف انتظار؛ `sem_signal/sem_wait`.
- `sync/rwlock`: دو شمارنده (خواننده/نویسنده) با اولویت نویسنده برای جلوگیری از گرسنگی.
- ترتیب پیاده‌سازی: spinlock → semaphore → mutex → rwlock (هرکدام با تست host شبیه‌سازی چندنخی).

### apic/acpi/power — پلتفرم
- `apic/apic`: تشخیص LAPIC از MADT (آدرس 0xFEE00000 پیش‌فرض)، غیرفعال‌کردن PIC legacy، گره‌گرفتن IPI و تایمر LAPIC (بجای PIT برای هر CPU).
- `acpi/acpi`: جستجوی RSDP در EBDA/0xE0000-0xFFFFF، RSDT/XSDT، MADT (هسته‌ها)، FADT (PM base)، DSDT (اختیاری، فقط AML دامنه‌ی پاور).
- `power/power`: حالت‌های S1/S5 از FADT — PM1a_CNT؛ خاموشی ACPI-safe و پشتیبان triple-fault reset.

### input — ورودی ✅ (بخش بزرگ انجام شد)
- ~~`input/keyboard`~~ → پیاده‌سازی شد در `io/io.c` (i8042، scancode set 1 → ASCII، ring buffer، IRQ1 از هر دو مسیر PIC/IOAPIC).
- ~~`input/mouse`~~ → پیاده‌سازی شد در `io/mouse.c`: PS/2 AUX با init کامل 8042، هندلر IRQ12، پارس پکت ۳بایتی با resync/اشباع سرریز (تست سینتتیک در tests.c)، توزیع روی vec 44 (PIC یا IOAPIC طبق ISO MADT)، لایه‌ی UI (`ui/ui_gfx.c` مکان‌نمای اسپرایتی + `ui/ui.c` درگ پنجره/پاپ‌آپ/فرمان mouse) و تست بصری QMP (`scripts/mouse_visual_test.py`).
- `input/event_loop` (صف رینگ واحد کیبورد/موس/تایمر) — هنوز باز؛ امروز هر درایور مسیر خودش را دارد و UI از polling تیک استفاده می‌کند.

### fs — فایل‌سیستم ✅ (TFSD: اینودار، ژورنال‌دار، ماندگار)
- `fs/ata.c`: درایور ATA PIO (primary master، LBA28، polling خالص). هر فرمان
  ۱ سکتور با حلقه‌ی paced word + io_wait و FLUSH CACHE در پایان هر عملیات
  نوشتن — الگوی اثبات‌شده روی مسیر داده‌ی IDE در QEMU/TCG (BUG-007).
- `fs/tfsd.c`: **TFSD** — فایل‌سیستم ماندگار با امضای اختصاصی **«1HrL»**:
  - بلاک **4KiB** (8 سکتور، هم‌تراز LBA)؛ ناحیه: LBA 0x11000 تا انتهای
    تصویر ≈ ۳۰MB (7680 بلاک).
  - **سوپربلاک + نسخه‌ی آینه‌ای** (بلاک 0 و 1) با CRC32 روی کل سکتور؛
    mount: اولی → اگر خراب بود آینه؛ هردو نامعتبر → فرمت تازه.
  - **جدول inode**: 256 اینود × 128B (8 بلاک)، هر اینود CRC32 دارد؛
    12 اشاره‌گر مستقیم + 1 غیرمستقیم (فایل تا ~4MB).
  - **دایرکتوری‌ها فایل هستند** از dirent های 264 بایتی (NAME_MAX 255)،
    **مسیر تا 255 کاراکتر** با resolve جزء-به-جزء؛ شل: `ls [path]`,
    `mkdir`, `rmdir`, `cat/write/rm path`.
  - **چکسام**: سوبلاک، هر اینود، هدر ژورنال + CRC محتوای هر فایل که در
    get() راستی‌آزمایی می‌شود؛ اینود خراب → **قرنطینه** در mount و حذف
    dirent رها شده (fsck-lite) تا slot آزاد هرگز alias نشود (BUG-010).
  - **ژورنالینگ (redo WAL)**: هر جهش = یک تراکنش — هدر ژورنال (لیست
    بلاک‌ها + CRC + رکورد commit) → payload ها → commit → apply →
    checkpoint سوبلاک. recovery در mount آخرین تراکنش committed را
    دوباره اعمال می‌کند (`journal: replayed tx seq N`).
  - **تخصیص بدون بیت‌مپ روی دیسک**: وضعیت آزاد/اشغال از جدول inode ها
    «مشتق» می‌شود (مثل حسابداری ضمنی) — هیچ بیت‌مپی روی دیسک نیست که
    خراب شود؛ همه‌ی IO از بافر bounce استاتیک می‌گذرد (هیچ صفحه‌ی heap
    به ATA داده نمی‌شود).
- `fs/ramfs.c`: همان ramfs قبلی (۱۶ slot / 64KiB) — بک‌اند تست و fallback.
- `fs/store.c`: لایه‌ی یکپارچه: TFSD وقتی دیسک هست، وگرنه ramfs؛ seed فقط
  روی فرمت تازه (+ پوشه‌ی docs) و sysinfo زنده هر بوت.
- تأیید durability: تست ۱۹ (crash-put → remount → replay؛ فساد اینود →
  قرنطینه؛ مسیر تو در تو) + `scripts/qmp_disk_test.py` (write →
  `system_reset` → بوت دوم → فایل سر جایش).
- آینده: multi-tx journal ring، perms/uid، vnodes روی TFSD.

### user — Ring 3 و دروازه‌ی syscall ✅ (0.9)
- مسیر ورود به CPL 3: `thread_create_user` یک فریم کامل iret (ss/rsp/
  rflags/cs=0x1B/rip) روی پشته‌ی کرنلی تسک می‌سازد؛ `switch_ctx`
  «برمی‌گردد» به `user_iret_trampoline` که اول `sched_finish_switch`
  (آزادکردن rq_lock به‌ارث‌رسیده + اسلحه‌ی TSS.rsp0) و بعد iretq اجرا
  می‌کند. بدون آن قفلِ زمان‌بند برای همیشه گره می‌خورد.
- **TSS.rsp0 پ-تسک**: `sched_finish_switch` در هر resume کادر پشته‌ی
  کرنلی تسک جاری را در TSS می‌گذارد — وقفه‌ی هر تسک ring3 روی پشته‌ی
  خودش فرود می‌آید.
- `user/syscall.c`: گیت IDT وکتور 0x80 با **DPL=3** (0xEE) و استاب
  اختصاصی `isr128`. SYS_WRITE (console)، SYS_EXIT (مرگ تسک از مسیر
  عادی `sched_die`)، SYS_UPTIME.
- `user/uload.c`: باینری فلت کاربر در ایمیج (بایت 48MiB، سرآیند
  «TVRU») → صفحات با `PAGE_USER` → process «hello» + attach + launch.
- **taskهای ring3 فقط روی BSP** (cpu_pin=0): GDT اسکلت AP ها TSS
  ندارد — پین‌کردن در `schedule()` پیاده شده.
- فیکس حیاتی: `page_map` حالا بیت U/S را روی جداول میانیِ **از قبل
  ساخته‌شده توسط بوت‌لودر** هم ارتقا می‌دهد (BUG-012) — وگرنه اولین
  fetch کاربر با U/S page fault می‌خورد.
- **لایه‌ی فایل (0.7)**: SYS_OPEN/READ/CLOSE + SYS_WRITE با fd. TFSD
  کل-فایل کار می‌کند، پس fd = بافر 4KiB کرنلی: حالت خواندن در open
  کل فایل را می‌گیرد و با cursor سرو می‌کند؛ حالت نوشتن در close با
  tfsd_put روی فایل‌سیستم journal دار flush می‌شود. fd ها مالک‌دارند
  (owner tid) و مسیر user فقط printable-ASCII با کران 255.
- **آرشیو کاربر TVRA v2**: سکتور 0 سرآیند، سکتور 1 دایرکتوری
  (name[16]+size+entry VA+off) و payload ها؛ هر برنامه یک اسلات
  1MiB VA (0x10000000 + i·0x100000) و پشته‌ی user جدا. `uload_ent_t`
  باید packed باشد — u64 بدون packed، sizeof را 40 می‌کند و parser
  از mkimage (گام 36) جدا می‌شود (BUG-013).
- **فضای آدرس اختصاصی + fork (0.9)**: هر برنامه‌ی ring-3 یک
  PML4 خصوصی دارد (page_new_pml4_user: کپی کامل نیمه‌ی کِرنل
  شامل ناحیه‌ی per-CPU در PML4[16]، و بازسازی نیمه‌ی پایین به
  شکل «کپی PDPT پایین + deep-copy در 0-1GB با خالی‌کردن بازه‌ی
  کاربر 0x10000000-0x12000000») تا VGA/LAPIC/IOAPIC زیر CR3
  فرزند زنده بمانند ولی صفحه‌های برنامه‌های دیگر نشت نکنند.
  scheduler در هر switch با sched_switch_as فقط یک نوشتن CR3
  می‌کند (task های ring-3 → AS مالک، بقیه → بوت).
- **SYS_FORK داخل gate**: کپی تک‌تک صفحات حاضرِ کاربر والد از
  طریق پنجره‌ی کپی (PAGE_COPY_VA در PML4[400]) و page_map_into
  (رقص CR3 + page_map اثبات‌شده)؛ فرزند یک TCB با فریم کامل
  والد می‌گیرد (user_iret_full_trampoline: پس از switch_ctx،
  ثبات‌های volatile قبل از iretq بازیابی می‌شوند، rax=0) و
  والد rax=pid فرزند. SYS_WAITPID در gate با thread_sleep_ms
  روی exited/exit_code پ-پروسس بلاک می‌شود.
- **stdin خط‌محور (0.8)**: ترمینال کرنل با فرمان `sh` کیبورد را
  تحویل می‌دهد (ui_desktop_key → syscall_stdin_push؛ echo هم در
  همان مسیر). SYS_READ(0) داخل gate با thread_sleep_ms بلاک
  می‌شود — امن چون gate روی پشته‌ی کرنلی همان thread اجرا می‌شود.
  تحویل خط بین producer/consumer با test-and-set spinlock
  (__ATOMIC_ACQUIRE/RELEASE) محافظت می‌شود: تک‌هسته با volatile
  جواب می‌داد ولی روی SMP هسته‌ی دوم گاهی ready==1 را با محتوای
  stale می‌دید و خط ناقص می‌خواند (BUG-015).
- **uload_spawn(name)**: اجرای یک برنامه از آرشیو روی تقاضا؛ فرمان
  `sh` ترمینال کرنل با آن شل تازه می‌سازد (اگر شل دیگری روی stdin
  بلاک نباشد). خروج sh خودش حالت کیبورد را پس می‌دهد.
- **لینک کاربر**: user.ld.tmpl با PHDRS (text R-X / data RW-) —
  هشدار RWX لینکر حذف؛ بدون شکاف صفحه بین text و data چون لودر
  باینری تخت است و .bss (NOBITS) فقط داخل صفحاتِ هم‌اندازه‌ی
  باینری پوشش می‌گیرد (BUG-014).
- برنامه‌ها: `user/hello.c` (0x10000000)، `user/fsdemo.c`
  (0x10100000) و `user/sh.c` (0x10200000) از قالب `user/user.ld.tmpl`
  با @BASE@ لینک می‌شوند؛ اعداد syscall ها دستی آینه شده‌اند
  (userland هدر کرنل ندارد).

### drivers — فریم‌ورک درایور ✅ (0.5)
- `drivers/drvman.c`: **مدیر درایور + لودر** — رجیستری بیلت-این ها و
  حلقه‌ی load: هر دستگاه در برابر هر درایور `probe()` می‌شود؛ اولین
  match وصل می‌شود و `start()` آن را online می‌کند (اولین match برنده).
- `drivers/devmgr.c`: **مدیر دستگاه** — جدول نمونه‌های دستگاه + شمارش
  دستگاه‌های legacy (ata0 فقط وقتی دیسک پاسخ داده، com1/vga0/ps2).
- `drivers/pci.c`: **شمارنده‌ی PCI** — کانفیگ‌اسپیس CF8/CFC، اسکن
  multi-function (func 0..7) با BAR0 و IRQ line؛ روی i440fx: host
  bridge، ISA bridge، VGA bochs و (وقتی `-nic user,model=e1000`)
  e1000 در slot 3.
- `drivers/blkdev.c`: **لایه بلوک** — رجیستر عملیات خواندن/نوشتن +
  آمار سکتور؛ تست ۲۰ عبور مستقیمِ داده از این لایه را با مسیر خام ATA
  مقایسه می‌کند (بایت‌به‌بایت یکسان).
- `drivers/devtree.c`: **درخت سخت‌افزار** — خروجی فرمان `drivers` از
  مسیر ui_term_print (با ksprintf جدید در kprintf).
- درایورها: `ata_drv.c` (بلوکی، پشتش fs/ata.c)، `serial_drv.c` و
  `monitor_drv.c` (char/display؛ پورت‌ها io-owned)، `net_e1000.c`
  (**واقعی**: MMIO با vmm_map 64KB، خواندن MAC از RAL + وضعیت لینک —
  حلقه‌های rx/tx گام بعد)، `sata_ahci.c` و `usb_uhci.c` (پروب کلاس PCI
  صادقانه — اسکلت؛ در ماشین پیش‌فرض غایب‌اند و بی‌صدا می‌مانند).
- بیلد هر دو سیستم اکنون با `-Werror` است (هم‌تراز با محیط WSL کاربر).

### syscall — رابط کرنل
- `syscall/syscall`: گیت ورود int 0x80 (بعداً `syscall/sysret`)؛ جدول شماره‌های syscall (read/write/open-style روی VFS آینده، getpid، sleep، …)؛ ذخیره/بازگردانی context در ISR مشترک.

### پس از آن: user space و Ring 3
1. GDT سگمنت‌های ring3 (کد/داده + RPL=3) و TSS.rsp3 — پایه از قبل در gdt_init آماده است.
2. صفحه‌بندی per-process با bits U/S؛ جداسازی space ها.
3. `process_create_elf` بارگذار ELF64 user + استک ring3 + iretq به سطح ۳.
4. syscalls با `int 0x80` → بعداً مهاجرت به `syscall/sysret` (فقط برای ورود ring3 معتبر).
5. ~~VFS ساده (ramfs)~~ → ramfs انجام شد (`fs/ramfs.c`، شل ls/cat/write/rm)؛ VFS مشترک بعد از ring3.

### ترتیب پیشنهادی کل
`boot سبز شدن کامل` → `sync` → `apic` → `input` → `syscall` → `ring3/user space` → `acpi/power` → `filesystem+drivers` → در هر مرحله تست‌های host + تست QEMU سریال‌محور.

## ۴. قراردادهای کدنویسی این پروژه

- هر trace بوت باید استک-متوازن و مستقل از سگمنت باشد؛ خروجی سریال در `bits 64` فقط با putc64.
- بعد از هر فراخوانی BIOS در حالت unreal، حتماً `restore_flat`.
- هیچ فراخوانی BIOS بعد از ساخت جدول‌های صفحه مجاز نیست.
- تست‌های منطق خالص (crypto/ipc/string/bitmap) روی host با ctest؛ تست‌های سخت‌افزاری فقط از مسیر QEMU سریال.
