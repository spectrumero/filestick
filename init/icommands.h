#ifndef ICOMMANDS_H
#define ICOMMANDS_H

void i_ebreak(int argc, char **argv);
void i_hexdump(int argc, char **argv);
void i_peek(int argc, char **argv);
void i_poke(int argc, char **argv);
void i_receive_xmodem(int argc, char **argv);
void i_ls(int argc, char **argv);
void i_configure(int argc, char **argv);
void i_mkdir(int argc, char **argv);
void i_chdir(int argc, char **argv);
void i_rm(int argc, char **argv);
void i_mv(int argc, char **argv);
void i_mount(int argc, char **argv);
void i_umount(int argc, char **argv);

#endif

