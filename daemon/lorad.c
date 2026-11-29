#include <gpiod.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>
#include <syslog.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <errno.h>
#include <string.h>

#ifndef USE_LORA_CHAR_DEVICE
#define USE_LORA_CHAR_DEVICE 0
#endif

#if USE_LORA_CHAR_DEVICE
    #define FILE_PATH        "/dev/lorarc"
    #define PSK              "LORA_SPH_915:"
    #define PSK_LEN          (sizeof(PSK) - 1)
#else
    #define FILE_PATH        "/tmp/lorarc_cmd"
#endif

#define CONSUMER             "lorarc"

#define GREEN_CHIP           "gpiochip0"
#define GREEN_LINE           29 // active-high

#define RED_CHIP             "gpiochip1"
#define RED_LINE             2  // active-low

// Behavior is undefined if the signal handler doesn't refer to a volatile sig_atomic_t
static volatile sig_atomic_t got_sig = 0;

static void signal_handler(int sig) 
{
    (void)sig;
    got_sig = 1;
}

int main(void) 
{
    openlog("lorarc", LOG_PID | LOG_PERROR, LOG_DAEMON);
    
    struct sigaction sa = {0};
    sa.sa_handler = signal_handler;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    
#if !(USE_LORA_CHAR_DEVICE)
    unlink(FILE_PATH);
    if (mkfifo(FILE_PATH, 0666) < 0) 
    {
        syslog(LOG_ERR, "mkfifo failed: %m");
        return 1;
    }    
#endif
    int cmd_fd = open(FILE_PATH, O_RDONLY);
    if (cmd_fd < 0) 
    {
        syslog(LOG_ERR, "open %s failed: %m", FILE_PATH);
#if !(USE_LORA_CHAR_DEVICE)
        // Prevent deletion of the char device
        unlink(FILE_PATH);
#endif
        return 1;
    }
    
    struct gpiod_chip *chip0 = gpiod_chip_open_by_name(GREEN_CHIP);
    struct gpiod_chip *chip1 = gpiod_chip_open_by_name(RED_CHIP);
    if (!chip0 || !chip1) 
    {
        syslog(LOG_ERR, "gpiod_chip_open_by_name failed: %m");
        return 1;
    }
    
    struct gpiod_line *green = gpiod_chip_get_line(chip0, GREEN_LINE);
    struct gpiod_line *red   = gpiod_chip_get_line(chip1, RED_LINE);
    if (!green || !red)
    {
        syslog(LOG_ERR, "gpiod_chip_get_line failed: %m");
        return 1;
    }
    
    // Initialize both LEDs OFF (0)
    int green_rc = gpiod_line_request_output(green, CONSUMER, 0);
    int red_rc = gpiod_line_request_output_flags(red, CONSUMER, GPIOD_LINE_REQUEST_FLAG_ACTIVE_LOW, 0);
    if (green_rc < 0 || red_rc < 0)
    {
        syslog(LOG_ERR, "gpiod_line_request_output failed: %m");
        return 1;
    }
        
    syslog(LOG_INFO, "lorarc daemon started (states [0-3]: Red MSB, Green LSB)");
        
#if (USE_LORA_CHAR_DEVICE)
    // Just enough room for the PSK, null terminator, and command!    
    char buf[PSK_LEN + 2];
#else
    char buf[2];
#endif
        
    while (!got_sig) 
    {
        ssize_t n = read(cmd_fd, buf, sizeof(buf) - 1);
        if (n == -1) 
        {
            if (errno == EINTR)
                break;
                
            syslog(LOG_ERR, "read failed: %m");
                continue;
        }
            
        // EOF
        if (!n)
        {
#if !(USE_LORA_CHAR_DEVICE)
            // On EOF pipe is closed and should be reopened
            close(cmd_fd);
            cmd_fd = open(FILE_PATH, O_RDONLY);
            if (cmd_fd < 0)
            {
                if (errno == EINTR)
                    break;
                
                syslog(LOG_ERR, "reopen %s failed: %m", FILE_PATH);
                break;
            }
#endif
            // Go back to blocking on read()
            continue;
        }
            
        // Append a null terminator
        buf[n] = '\0';
        char cmd_char = '\0'; 
#if USE_LORA_CHAR_DEVICE
        // PSK is present and valid
        if ((size_t)n > PSK_LEN && strncmp(buf, PSK, PSK_LEN) == 0)
            cmd_char = buf[PSK_LEN];
        else
            syslog(LOG_WARNING, "Rejected frame with invalid PSK");
#else
        // No PSK so the first char is the command
        cmd_char = buf[0];
#endif
        // Implicit C ASCII '0'-'3' mapped to 48-51 see
        uint8_t num = (uint8_t)(cmd_char - '0');
        
        // Values less than '0' in ASCII will wrap to be greater than 3 after parsing as unsigned
        // See: ISO C §6.3.1.1
        if (num <= 3) 
        {
            int bit_green = (num >> 0) & 1;
            int bit_red   = (num >> 1) & 1;
                
            green_rc = gpiod_line_set_value(green, bit_green);
            red_rc = gpiod_line_set_value(red, bit_red);
            if (green_rc < 0 || red_rc < 0)
            {
                syslog(LOG_ERR, "gpiod_line_set_value failed: %m");
                continue;
            }
            syslog(LOG_INFO, "Set LED state %u (Red:%d, Green:%d)", num, bit_red, bit_green);
        }
    }
        
        // Turn both LEDs OFF
        gpiod_line_set_value(green, 0);
        gpiod_line_set_value(red, 0);
        
        // Release the LEDs
        gpiod_line_release(green);
        gpiod_line_release(red);
        
        // Close FDs
        gpiod_chip_close(chip0);
        gpiod_chip_close(chip1);
        close(cmd_fd);
        
#if !(USE_LORA_CHAR_DEVICE)
        unlink(FILE_PATH);
#endif
        
        syslog(LOG_INFO, "lorarc daemon stopped");
        closelog();
        return 0;
}
