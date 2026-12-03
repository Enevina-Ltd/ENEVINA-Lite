#include "cottage/cn105_read_retry.hpp"
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
using namespace enevina::cottage;
#define CHECK(x) do { if(!(x)) { std::fprintf(stderr,"%d: %s\n",__LINE__,#x); std::abort(); } } while(false)

int main() {
    CHECK(cn105_read_max_attempts==2);
    CHECK(cn105_read_response_timeout_ms>=4000);
    CHECK(cn105_read_connect_timeout_ms>=2000);
    CHECK(cn105_should_retry_read(-11,0));
    CHECK(cn105_should_retry_read(-5,0));
    CHECK(cn105_http_connection_refused==-1);
    CHECK(cn105_read_retryable(-1));
    CHECK(cn105_should_retry_read(-1,0));
    CHECK(!cn105_should_retry_read(-1,1));
    CHECK(!cn105_should_retry_read(-11,1));
    CHECK(!cn105_should_retry_read(-5,1));
    for(int code : {200,201,204,301,400,401,403,404,500,0,-2,-3,-4,-6,-7,-8,-9,-10}) {
        CHECK(!cn105_should_retry_read(code,0));
    }
}
