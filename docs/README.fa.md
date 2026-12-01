# TavrixOS — هسته‌ی ماژولار x86-64

TavrixOS یک هسته‌ی آموزشی-تحقیقی ۶۴بیتی برای x86-64 است که از بوت BIOS تا long mode را با زنجیره‌ی دوردی خودش طی می‌کند و کاملاً مستقل از بوت‌لودر طراحی شده است.

## وضعیت فعلی — نسخه‌ی 0.10.1 (نوامبر ۲۰۲۶)

| مرحله‌ی بوت | وضعیت | تأیید |
|---|---|---|
| stage1 (بوت‌سکتور ۱۶بیتی، تشخیص رسانه + آماده‌سازی stage2) | ✅ کار می‌کند | trace سریال `1Hr` (HDD) / `1Dr` (CD) |
| stage2: E820، query درایو، bootinfo | ✅ کار می‌کند | `[2][m][q][b]` |
| unreal mode + لود برشی 64KiB کرنل از LBA 0x10000 (بایت 32MiB) | ✅ کار می‌کند | `[u]*+i.*[k]` |
| ساخت جدول صفحات (identity 0..8MB + پنجره‌ی -2GiB + LFB) | ✅ کار می‌کند | `[P]` |
| گذار long mode (PE→PAE→LME→PG→far jmp) | ✅ کار می‌کند | `ABCDEF` + `L\n` در CS64 |
| پرش به کرنل در 0xFFFFFFFF80100000 | ✅ کار می‌کند | «K» چاپ می‌شود؛ بوت کامل تا دسکتاپ |
| مود گرافیکی VBE 800×600 در stage2 + دسکتاپ کرنل | ✅ کار می‌کند | اسپلش، پنل وضعیت، ترمینال روی LFB |
| ماوس PS/2 (IRQ12) + مکان‌نما + درگ پنجره | ✅ کار می‌کند | `scripts/mouse_visual_test.py` |
| **TFSD** — فایل‌سیستم اینودار با سوپربلاک، بلاک 4K، چکسام CRC، ژورنال redo و مسیر 255 + شل با پشتیبانی مسیر/mkdir | ✅ کار می‌کند | `scripts/qmp_disk_test.py` (system_reset) + تست ۱۹ |
| **فریم‌ورک درایور** — مدیر+لودر درایور، مدیر دستگاه، درخت سخت‌افزار، لایه بلوک، شمارنده PCI + درایورهای ata/serial/monitor/e1000/sata/usb | ✅ کار می‌کند | تست ۲۰ + `drivers` در شل + `scripts/net_demo.py` |
| **Ring 3 + syscall** — دروازه‌ی int 0x80 با DPL=3، TSS با rsp0 پ-تسک، سگمنت‌های user، لودر آرشیو چند-برنامه‌ای از ایمیج، process حقیقی «hello» | ✅ کار می‌کند | تست ۲۱ + لاگ `[user] hello ... exited with code 0` |
| **userland فایل‌محور** — SYS_OPEN/READ/CLOSE روی TFSD (journal + CRC) از CPL 3، جدول fd پ-پروسس، برنامه‌ی «fsdemo» که فایل می‌سازد/می‌نویسد/می‌خواند | ✅ کار می‌کند | تست ۲۲ + `fsdemo.txt` روی دیسد بعد از reboot (`ls`) |
| **شل ring-3** — برنامه‌ی «sh» با stdin خط‌محور (SYS_READ(0))، تحویل کیبورد با فرمان `sh` در ترمینال کرنل، دستورهای echo/write/cat/uptime از CPL 3 | ✅ کار می‌کند | تست ۲۳: تزریق `probe` → خروج 77 (تک‌هسته و ۴هسته) |
| **fork/waitpid با فضای آدرس اختصاصی** — هر برنامه‌ی ring-3 در PML4 خودش (CR3-switch در scheduler)، SYS_FORK کپی کامل صفحات کاربر، SYS_WAITPID با کد خروج، اثبات ایزولاسیون از CPL 3 با «forkdemo» | ✅ کار می‌کند | تست ۲۴: فرزند exit 42، حافظه‌ی پدر دست‌نخورده، دو root متمایز (تک‌هسته و ۴هسته) |
| **جدول fd پ-پروسس + وراثت در fork** — جدول فایل داخل process_t (۱۶ fd خصوصی)، SYS_FORK جدول را کپی می‌کند (dup)، خروج فرایند همه‌ی fd ها را flush می‌کند؛ «fddemo» اثبات می‌کند fd پدر از بستن فرزند جان سالم به در می‌برد | ✅ کار می‌کند | تست ۲۵: exit 42/0 + بررسی TFSD سمت کرنل (child.txt = FROM-CHILD) |
| تست‌های خود کرنل (۱۹ مورد در دو فاز) | ✅ 19/19 | `ALL TESTS PASSED` روی سریال |

## بیلد

```bash
bash scripts/build_direct.sh      # بیلد مستقیم با gcc/nasm (سریع‌ترین مسیر)
cmake -B build-cmake -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-x86_64.cmake \
  && cmake --build build-cmake    # همان خروجی‌ها با CMake (WSL)
```

خروجی‌ها: `build/tavrix.elf → kernel.bin → tavrix.img` (HDD raw 64MiB) و `tavrix.iso` (El Torito). قرارداد لِی‌اوت: LBAهای 0..0xFFFF فقط ناحیه‌ی بوت‌لودر/BIOS و تصویر کرنل از بایت 32MiB (LBA 0x10000 روی هارد / LBA 16384 روی CD) — جدول کامل در `docs/ARCHITECTURE.fa.md` و راستی‌آزمایی خودکار با `python3 scripts/verify_layout.py`.

## بوت سریع با QEMU

```bash
qemu-system-x86_64 -m 512 -drive file=build/tavrix.img,format=raw \
  -serial stdio
# یا بوت از CD:
qemu-system-x86_64 -m 512 -cdrom build/tavrix.iso -boot d -serial stdio
```

trace بوت روی COM1 چاپ می‌شود؛ معنی حروف در `docs/DEBUGLOG.fa.md` آمده است. بدون سوییچ display، پنجره‌ی QEMU همان دسکتاپ گرافیکی را نشان می‌دهد.

## ساختار مخزن

```
boot/        stage1.asm (512B) + stage2.asm (4KiB, گذار 16→64 بیتی + VBE 800x600)
arch/x86-64/ entry.asm، gdt.asm، idt.asm، isr.asm، cpu.asm، context.asm، ap_trampoline.asm
kernel/      kernel.c، kprintf، string، tests (۱۸ تست در دو فاز)
gdt/ idt/    مدیریت سگمنت‌ها و گیت‌های وقفه (سگمنت‌های یوزر + TSS)
cpu/ io/     پرت‌ها، سریال، VGA، کیبورد، ماوس PS/2 (io/mouse.c)
fs/          ata.c (ATA PIO)، tfsd.c (TFSD با امضای 1HrL: 4K/inode/چکسام/ژورنال)، ramfs.c، store.c
user/        syscall.c (دروازه‌ی int 0x80 + fd + stdin + fork)، uload.c (آرشیو کش‌شده + spawn در AS اختصاصی)، hello.c، fsdemo.c، sh.c، forkdemo.c، fddemo.c، user.ld.tmpl
drivers/     drvman.c (مدیر+لودر)، devmgr.c، pci.c، blkdev.c، devtree.c،
             ata_drv.c، serial_drv.c، monitor_drv.c، net_e1000.c، sata_ahci.c، usb_uhci.c
acpi/ apic/  ACPI (RSDP/MADT) و LAPIC/IO-APIC + تایمر کالیبره + SMP INIT/SIPI
memory/      pmm/vmm/heap/slab
scheduler/ threads/ process/ session/ time/ timer/
ipc/ crypto/ pmitc (pack/ack/track) + uuid؛ sha256/512، hmac، ed25519، crc32
ui/          ui.c (اسپلش/دسکتاپ/شل)، ui_gfx.c (رندر LFB + مکان‌نما)، font.c
scripts/     build_direct.sh، mkimage.py، verify_layout.py، qmp_shell_test.py، qmp_disk_test.py، mouse_visual_test.py، ...
docs/        همین مستندات + screenshots/
```

## اصل طراحی: استقلال کرنل از بوت‌لودر

بوت‌لودر **فقط** وظیفه‌ی روشن‌کردن سخت‌افزار و رساندن CPU به long mode و گذاشتن کرنل در حافظه را دارد؛ بعد از `jmp rax` دیگر هیچ وابستگی‌ای وجود ندارد:

- کرنل **GDT و IDT خودش** را می‌سازد و لود می‌کند (`gdt_init()` و `idt_init()` — سگمنت‌های یوزر و TSS هم آماده می‌شوند).
- بوت‌لودر فقط یک ساختار `bootinfo_t` ثابت (آدرس 0x7000) جا می‌گذارد: magic، اندازه و آدرس فیزیکی کرنل، نوع رسانه، block size، تعداد و آدرس نقشه‌ی حافظه‌ی E820.
- هیچ مسیر کدی از بوت‌لودر بعد از handoff صدا زده نمی‌شود؛ حذف یا جایگزینی stage1/stage2 (مثلاً با GRUB/multiboot) تنها تغییری در bootinfo می‌خواهد.

## مهاجرت به ACPI/APIC (نوامبر ۲۰۲۶)

مهاجرت از PIC 8259 به LAPIC/IOAPIC از طریق جدول‌های firmware انجام شد: اسکن RSDP (EBDA و 0xE0000)، پیمایش XSDT/RSDT با اعتبارسنجی checksum، پارس MADT (LAPIC/IOAPIC/ISO) و سپس فعال‌سازی LAPIC، کالیبراسیون تایمر LAPIC با تیک‌های PIT در حال کار، مسیریابی GSIها طبق Interrupt Source Override ها، ماسک کامل PIC و **تأیید مهاجرت** (تیک‌ها باید از مسیر جدید جریان یابند وگرنه fallback به PIC). EOI همیشه به هر دو کنترلر داده می‌شود تا هیچ مسیری EOI خود را از دست ندهد. traceهای سریال: `[acpi]` و `[apic]`.

## SMP (نوامبر ۲۰۲۶)

هسته‌های ثانویه از روی MADT با INIT/SIPI بیدار می‌شوند؛ trampoline مستقل در صفحه‌ی فیزیکی 0x6000 آنها را از real mode به long mode می‌برد (روی CR3 BSP)، هر AP با stack و LAPIC خودش `ap_main()` را اجرا و پارک می‌شود. trace سریال: `[smp] madt cpus N, M AP(s) online + parked` و تست `[test] smp ap bring-up`.

## مود گرافیکی + ماوس (نوامبر ۲۰۲۶)

- **VBE در stage2**: پروب مودهای 800×600 با لینک‌بانک 8bpp، دستور `int 10h AX=4F02h` با بیت LFB، مپ لینک‌فریم‌بافر در پنجره‌ی -2GiB (دو صفحه‌ی 2MiB) و عبور `fb_*` از bootinfo. بدون VBE، مسیر VGA متنی 80×25 بدون تغییر کار می‌کند.
- **رندر کرنل**: `ui/ui_gfx.c` هر سلول متن را با فونت بیت‌مپ 8×16 (`ui/font.c`، 224 گلیف CP437) روی LFB می‌کشد؛ پالت BGRX. یک shadow grid (attr/ch هر سلول) نگه‌داری می‌شود تا مکان‌نما پس‌زمینه‌ی خودش را از آن بازسازی کند — هیچ پیکسل کهنه‌ای از مکان‌نما باقی نمی‌ماند.
- **ماوس PS/2** (`io/mouse.c`): راه‌اندازی کامل 8042 (فعال‌سازی AUX، config byte با IRQ12، set defaults 0xF6، enable reporting 0xF4 با چک ACK و timeout در همه‌جا)، هندلر IRQ12 با resync روی بیت 3، پارس پکت ۳بایتی (علامت، دکمه‌ها، اشباع سرریز). مسیر توزیع: PIC (vec 44) یا IOAPIC طبق ISO MADT — trace: `[io] ... + PS/2 mouse IRQ12` و `mouse gsi 12->vec 44`.
- **تعامل UI**: مکان‌نمای فلش با تیک 16ms، درگ پنل خوش‌آمد از نوار عنوانش، پاپ‌آپ وضعیت با کلیک راست، فرمان `mouse` در شل (مختصات/دکمه‌ها/شمارنده‌ی پکت‌ها).
- **تست**: `[test] mouse packet parse` (پارس سینتتیک: علامت، دکمه‌ها، سرریز، resync) + `scripts/mouse_visual_test.py` که از QMP رویداد ماوس تزریق می‌کند و با دیف پیکسلی جابجایی مکان‌نما، باز/بسته‌شدن پاپ‌آپ و درگ پنل را راستی‌آزمایی می‌کند (اسکرین‌شات‌ها در `docs/screenshots/`).

## چرا دو stage؟

همان‌طور که طراحی کرده‌ایم: **stage1 فقط ۱۶بیتی** است (بوت‌سکتور ۵۱۲ بایتی، محیط legacy BIOS) و کارش فقط لود stage2 است؛ **stage2** با همان محیط ۱۶بیتی شروع می‌کند، اطلاعات سخت‌افزار (E820، درایو) را قبل از خاموش‌کردن BIOS جمع می‌کند و سپس گذار به ۶۴بیتی را انجام می‌دهد. جداسازی دلیل ساده‌ای هم دارد: ۵۱۲ بایت برای گذار کامل جا نمی‌شود و E820/دریور دیسک قبل از خاموشی BIOS باید گرفته شود.

## تست

- **تست‌های خود کرنل** (دو فاز، روی ماشین هدف): فاز ۱ boot-context (string/mem، pmm، vmm، heap، slab، crypto core، ed25519، ack+uuid، pmitc pack، rtc، cpuid، ماوس، ramfs، diskfs، smp) و فاز ۲ threaded (fair-share scheduler، pmitc end-to-end، integrity، process/session/group). خلاصه‌ی grep-پسند: `--- verdict: 19 passed, 0 failed ---` و `ALL TESTS PASSED`.
- **تست بصری ماوس**: `python3 scripts/mouse_visual_test.py` (بوت + تزریق QMP + اسکرین‌داپ + دیف پیکسلی).
- **چک لِی‌اوت دیسک**: `python3 scripts/verify_layout.py` بعد از هر بیلد.

## موس USB کار می‌کند؟ (بله)

درایور TavrixOS با «موس PS/2 emulated» حرف می‌زند، نه با سخت‌افزار واقعی:
QEMU حرکت ماوس سمت میزبان (USB، بلوتوث، تاچ‌پد — فرقی نمی‌کند) را از
SDL/GTK/VNC می‌گیرد و برای مهمان به‌صورت پکت‌های PS/2 روی کانال AUX همان
i8042 (IRQ12) دوباره تولید می‌کند. به همین دلیل درایور PS/2 ما با هر ماوسی
که میزبان داشته باشد کار می‌کند — و برای همه‌ی سیستم‌عامل‌های مهمان در QEMU
این لایه پیش‌فرض است. نرخ نمونه‌برداری هم از 0.12.2 به 200Hz ست می‌شود.

تنها حالتی که به درایور جدید نیاز دارد: پاس‌دادن کنترلر USB واقعی به مهمان
(`-device qemu-xhci -device usb-tablet` و ...) که آن‌وقت استک USB HID لازم
است (uhci stub موجود است، HID نه) — در نقشه‌ی راه، ولی تا آن موقع PS/2
emulated پاسخگو و دقیق است. ضمناً usb-tablet پوینتر مطلق می‌دهد؛ ماوس PS/2
نسبی — مدل فعلی درایور روی دلتاها بنا شده.
