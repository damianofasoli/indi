/*******************************************************************************
  Copyright(c) 2025 Jasem Mutlaq. All rights reserved.

  INDI Alpaca Telescope Bridge - Handlers Implementation

  This program is free software; you can redistribute it and/or modify it
  under the terms of the GNU General Public License as published by the Free
  Software Foundation; either version 2 of the License, or (at your option)
  any later version.

  This program is distributed in the hope that it will be useful, but WITHOUT
  ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
  FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
  more details.

  You should have received a copy of the GNU Library General Public License
  along with this library; see the file COPYING.LIB.  If not, write to
  the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
  Boston, MA 02110-1301, USA.

  The full GNU General Public License is included in this distribution in the
  file called LICENSE.
*******************************************************************************/

#include "telescope_bridge.h"
#include "indilogger.h"
#include "device_manager.h"

#include <httplib.h>
#include <cmath>
#include <cstring>
#include <sstream>
#include <chrono>


#ifdef _USE_SYSTEM_JSONLIB
#include <nlohmann/json.hpp>
#else
#include <indijson.hpp>
#endif

using json = nlohmann::json;


/**
 * Compute Local Sidereal Time (LST) in hours [0, 24)
 *
 * @param longitude_deg  Observer's longitude in degrees (East positive, West negative)
 * @param tp             UTC time point (defaults to now)
 * @return               LST in decimal hours [0, 24)
 */
double TelescopeBridge::computeLST(double longitude_deg,
                                   std::chrono::system_clock::time_point tp = std::chrono::system_clock::now() )
{

    // Convert time_point to Julian Date
    // Unix epoch (1970-01-01 00:00:00 UTC) = JD 2440587.5
    using namespace std::chrono;
    double unix_seconds = duration<double>(tp.time_since_epoch()).count();
    double JD = 2440587.5 + unix_seconds / 86400.0;

    // Julian centuries from J2000.0 (JD 2451545.0)
    // double T = (JD - 2451545.0) / 36525.0;
    double JD0 = std::floor(JD - 0.5) + 0.5;  // JD at previous midnight
    double T = (JD0 - 2451545.0) / 36525.0;   // T at 0h UT

    // Greenwich Mean Sidereal Time (GMST) in seconds at 0h UT
    // IAU formula (Astronomical Almanac)
    double GMST_seconds = 24110.54841
                        + 8640184.812866 * T
                        + 0.093104      * T * T
                        - 6.2e-6        * T * T * T;

    // Add UT contribution: Earth rotates 360° in one sidereal day
    // 1 solar day = 1.00273790935 sidereal days
    //double UT_seconds = std::fmod(unix_seconds, 86400.0);
    double UT_seconds  = (JD - JD0) * 86400.0;         // seconds since midnight
    GMST_seconds += UT_seconds * 1.00273790935;

    // Convert to hours and normalize to [0, 24)
    double GMST_hours = std::fmod(GMST_seconds / 3600.0, 24.0);
    if (GMST_hours < 0.0) GMST_hours += 24.0;

    // Apply longitude offset (15°/hour)
    double LST = GMST_hours + longitude_deg / 15.0;

    // Normalize to [0, 24)
    LST = std::fmod(LST, 24.0);
    if (LST < 0.0) LST += 24.0;

    return LST;
}

double TelescopeBridge::getLST()  {
    
    bool computeFlag = true;
    double lst_alpaca;

    // Sidereal time is taken from Number if available  (Eqmod for example), otherwise it is computed
    auto lstNumber = m_Device.getNumber("TIME_LST");
    if (lstNumber.isValid()) {
        for(auto &wvn: lstNumber) {
            if (wvn.isNameMatch("LST")) {
                lst_alpaca = wvn.getValue(); 
                computeFlag=false;
                break;
            }
        }                
    } 

    if (computeFlag) {
        auto geoCoord = m_Device.getNumber("GEOGRAPHIC_COORD");
        if (!geoCoord.isValid())
        {
            throw std::runtime_error("GEOGRAPHIC_COORD property not found");
        }        
        double longitudeDeg = 0.0;
        INDI::PropertyNumber numberProperty(geoCoord);
        for (auto &num : numberProperty)
        {
            if (num.isNameMatch("LONG"))
            {
                longitudeDeg = num.getValue();
                break;
            }
        }     
        lst_alpaca = computeLST(longitudeDeg);        
    }  
    return lst_alpaca;  
}

bool TelescopeBridge::isAtHome() {
    bool result;
    INDI::Property eqCoord = m_Device.getProperty("EQUATORIAL_EOD_COORD");
    if (eqCoord) {
        double eps = 0.005;  // 18 arcseconds
        bool checkDEC = std::abs(std::abs(std::fmod(m_CurrentDEC, 180.0)) - 90.0) < eps;
        // North Pole m_CurrentDEC=90, South Pole m_CurrentDec=-90
        INDI::Property hoCoord = m_Device.getProperty("HORIZONTAL_COORD");
        if (hoCoord) {
            bool checkAZ = std::abs(std::fmod(m_CurrentAZ, 360.0)) < eps; 
            result = checkAZ && checkDEC; 
        }
        else {
            result = checkDEC && !m_IsEqCoordsSlewing; // we are checking also slewing (FindHome case) for stable (but not known) RA
        }
    }
    else {
        result = true;
    }    
    return result;
}

// Common Alpaca API methods
void TelescopeBridge::handleConnected(const httplib::Request &req, httplib::Response &res)
{
    std::lock_guard<std::mutex> lock(m_Mutex);

    bool isConnected = m_Device.isConnected();
    json response;

    // Handle PUT request to connect/disconnect
    if (req.method == "PUT")
    {
        try
        {
            // Parse form-urlencoded data from request body
            std::map<std::string, std::string> formData;
            DeviceManager::parseFormUrlEncodedBody(req.body, formData);

            // Check if Connected parameter exists
            if (formData.find("Connected") == formData.end())
            {
                sendResponseValue(res, false, false, "Missing Connected parameter");
                return;
            }

            // Convert Connected value to bool
            bool connected = (formData["Connected"] == "True" || formData["Connected"] == "true" ||
                              formData["Connected"] == "1");

            if (connected && !isConnected)
            {
                // Connect the device
                auto connectSw = m_Device.getSwitch("CONNECTION");
                if (connectSw)
                {
                    INDI::PropertySwitch switchProperty(connectSw);
                    switchProperty.reset();
                    switchProperty[0].setState(ISS_ON);
                    // Request to send the switch to the device
                    requestNewSwitch(switchProperty);
                    isConnectedAlpaca=true; 
                    m_IsTargetRASet=false; // reset
                    m_IsTargetDecSet=false; // reset
                    sendResponseValue(res, true);
                }
                else
                {
                    sendResponseValue(res, false, false, "Failed to connect device");
                }
            }
            else if (!connected && isConnected)
            {
                // DO NOT DISCONNECT DEVICE FROM INDI
                // JUST CONSIDER THAT THIS IS THE BEHAVIOUR
                // WITH TWO DISTINCT INDI CLIENTS, FOR EXAMPLE TWO CCDCIEL INSTANCES
                // SO LET'S BEHAVE ALPACA DISCONNECT IN A SIMILAR WAY TO NOT BREAK OTHER ALPACA OR INDI CLIENTS
                //  
                // Return value is false, because Alpaca requires it after Alpaca disconnection
                isConnectedAlpaca=false; 
                sendResponseValue(res,  false);

                // // Disconnect the device
                // auto connectSw = m_Device.getSwitch("CONNECTION");
                // if (connectSw)
                // {
                //     INDI::PropertySwitch switchProperty(connectSw);
                //     switchProperty.reset();
                //     switchProperty[1].setState(ISS_ON);
                //     // Request to send the switch to the device
                //     requestNewSwitch(switchProperty);
                //     sendResponseValue(res, false);
                // }
                // else
                // {
                //     sendResponseValue(res, true, false, "Failed to disconnect device");
                // }
            }
            else
            {
                // No change needed, return Alpaca connected value as in request
                isConnectedAlpaca=connected;
                if (isConnectedAlpaca) {
                    m_IsTargetRASet=false; // reset
                    m_IsTargetDecSet=false; // reset                    
                }                 
                sendResponseValue(res, connected);
            }
        }
        catch (const std::exception &e)
        {
            sendResponseValue(res, false, false, std::string("Invalid request: ") + e.what());
        }
    }
    else
    {
        // GET request
        sendResponseValue(res, isConnectedAlpaca);
    }
}

void TelescopeBridge::handleConnect(const httplib::Request &req, httplib::Response &res) {
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (!isConnectedAlpaca) {
        // ITelescope V4 async connect
        // Connect to INDI if it is not already connected
        bool isConnected = m_Device.isConnected();
        if (!isConnected) {
            // Connect the device
            auto connectSw = m_Device.getSwitch("CONNECTION");
            if (connectSw)
            {
                INDI::PropertySwitch switchProperty(connectSw);
                switchProperty.reset();
                switchProperty[0].setState(ISS_ON);
                // Request to send the switch to the device
                requestNewSwitch(switchProperty);
                // HERE NOT, ASYNC, isConnectedAlpaca=true;
                m_IsTargetRASet=false; // reset
                m_IsTargetDecSet=false; // reset
            }            
        }
        isConnectingAlpaca=true; 
    }
    sendResponseValue(res,true); // no return value for Alpaca, true is a conventional value
}

void TelescopeBridge::handleConnecting(const httplib::Request &req, httplib::Response &res) {
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);       
    sendResponseValue(res, isConnectingAlpaca);
}

void TelescopeBridge::handleDisconnect(const httplib::Request &req, httplib::Response &res) {
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (isConnectedAlpaca) {
        // ITelescope V4 async disconnect
        // Do not disconnect from INDI in any case
        isConnectingAlpaca=true; 
    }
    sendResponseValue(res,true); // no return value for Alpaca, true is a conventional value
}

void TelescopeBridge::handleName(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::string deviceName = m_Device.getDeviceName();
    sendResponseValue(res, deviceName);
}

void TelescopeBridge::handleDescription(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::string description = std::string("INDI Telescope: ") + m_Device.getDeviceName();
    sendResponseValue(res, description);
}

void TelescopeBridge::handleSupportedActions(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    json supportedActions = json::array(); // no custom supported actions for now
    sendResponseValue(res, supportedActions);
}

void TelescopeBridge::handleDriverInfo(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::string driverInfo = "INDI Alpaca Bridge";
    sendResponseValue(res, driverInfo);
}

void TelescopeBridge::handleDriverVersion(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::string version = "2.0";
    sendResponseValue(res, version);
}

void TelescopeBridge::handleInterfaceVersion(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    sendResponseValue(res, kInterfaceVersion);
}

// Telescope-specific properties
void TelescopeBridge::handleAlignmentMode(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);

    // Check if the telescope has a mount type property
    auto mountTypeSw = m_Device.getSwitch("TELESCOPE_MOUNT_TYPE");
    if (mountTypeSw)
    {
        INDI::PropertySwitch switchProperty(mountTypeSw);

        // ASCOM AlignmentMode values:
        // 0 = Alt/Az alignment
        // 1 = Polar (equatorial) alignment
        // 2 = German polar alignment

        // Check which mount type is active
        sendResponseValue(res, switchProperty.findOnSwitchIndex());
    }
    else
    {
        // If no mount type property is available, check if the telescope has horizontal coordinates
        bool hasHorizontalCoord = m_Device.getProperty("HORIZONTAL_COORD").isValid();
        bool hasEquatorialCoord = m_Device.getProperty("EQUATORIAL_EOD_COORD").isValid();

        if (hasHorizontalCoord && !hasEquatorialCoord)
        {
            sendResponseValue(res, 0); // Alt/Az alignment
        }
        else
        {
            // Default to German equatorial alignment
            sendResponseValue(res, 2);
        }
    }
}

void TelescopeBridge::handleAltitude(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    sendResponseValue(res, m_CurrentALT);
}

void TelescopeBridge::handleAzimuth(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    sendResponseValue(res, m_CurrentAZ);
}

void TelescopeBridge::handleCanPark(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    sendResponseValue(res, m_Device.getProperty("TELESCOPE_PARK").isValid());
}

void TelescopeBridge::handleCanPulseGuide(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    bool canPulseGuide = m_Device.getProperty("TELESCOPE_TIMED_GUIDE_NS").isValid() &&
                         m_Device.getProperty("TELESCOPE_TIMED_GUIDE_WE").isValid();
    sendResponseValue(res, canPulseGuide);
}

void TelescopeBridge::handleCanSetTracking(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    sendResponseValue(res, m_Device.getProperty("TELESCOPE_TRACK_STATE").isValid());
}

void TelescopeBridge::handleCanSetRightAscensionRate(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    sendResponseValue(res, m_Device.getProperty("TELESCOPE_TRACK_RATE").isValid());
}

void TelescopeBridge::handleCanSetDeclinationRate(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    sendResponseValue(res, m_Device.getProperty("TELESCOPE_TRACK_RATE").isValid());
}

void TelescopeBridge::handleCanSetGuideRates(const httplib::Request &req, httplib::Response &res) {
    INDI_UNUSED(req);
    sendResponseValue(res, m_Device.getProperty("GUIDE_RATE").isValid()); 
}

void TelescopeBridge::handleCanSetPark(const httplib::Request &req, httplib::Response &res) {
    INDI_UNUSED(req);
    sendResponseValue(res, m_Device.getProperty("TELESCOPE_PARK_OPTION").isValid()); 
}

void TelescopeBridge::handleCanSetPierSide(const httplib::Request &req, httplib::Response &res) {
    INDI_UNUSED(req);
    sendResponseValue(res, m_Device.getProperty("TARGETPIERSIDE").isValid()); 
}

void TelescopeBridge::handleCanSlew(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    sendResponseValue(res, true); // Only Async, see Telescope V4 Alpaca specifications.  But Nina requires canslew to true also (not only canslewasync to true)
}

void TelescopeBridge::handleCanSlewAltAz(const httplib::Request &req, httplib::Response &res) 
{
    INDI_UNUSED(req);
    sendResponseValue(res, false); // Only Async, see Telescope V4 Alpaca specifications
}

void TelescopeBridge::handleCanFindHome(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    bool canFindHome=false;
    INDI::Property property = m_Device.getProperty("TELESCOPE_HOME"); 
    // For Alpaca findhome is just as INDI GO HOME and
    // because INDI SET HOME (user defined one) is not defined, neither INDI FIND HOME (mount defined one) 
    // So we don't check FIND switch property
    // if (property.isValid()) {
    //     INDI::PropertySwitch switchProperty(property);
    //     for (auto &num : switchProperty)
    //     {
    //         if (num.isNameMatch("FIND"))
    //             canFindHome = true;
    //     }
    // }
    canFindHome=property.isValid();
    sendResponseValue(res, canFindHome);
}

void TelescopeBridge::handleCanUnpark(const httplib::Request &req, httplib::Response &res) {
    INDI_UNUSED(req);
    sendResponseValue(res, m_Device.getProperty("TELESCOPE_PARK").isValid());        
}

void TelescopeBridge::handleCanMoveAxis(const httplib::Request &req, httplib::Response &res)
{
       // Check if the Axis parameter exists in the query
        auto axisIt = req.params.find("Axis");
        if (axisIt == req.params.end())
        {
            sendResponseValue(res, json::array(), false, "Missing Axis parameter");
            return;
        }

        // Convert Axis value to int
        int axis = std::stoi(axisIt->second);

        // Validate axis value (0 = Primary/RA/AZ, 1 = Secondary/DEC/ALT)
        if (axis < 0 || axis > 1)
            sendResponseValue(res, false);
        else
            sendResponseValue(res, m_Device.getProperty("EQUATORIAL_EOD_COORD").isValid());
}

void TelescopeBridge::handleCanSlewAsync(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    sendResponseValue(res, m_Device.getProperty("EQUATORIAL_EOD_COORD").isValid());
}

void TelescopeBridge::handleCanSlewAltAzAsync(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    //sendResponseValue(res,m_Device.getProperty("HORIZONTAL_COORD").isValid());
    sendResponseValue(res, false); // SlewAltAzAsync is not supported 
}

void TelescopeBridge::handleCanSync(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    sendResponseValue(res, m_Device.getProperty("ON_COORD_SET").isValid());
}

void TelescopeBridge::handleCanSyncAltAz(const httplib::Request &req, httplib::Response &res) {
    INDI_UNUSED(req);
    sendResponseValue(res, false); // SyncAltAz is not supported
}

void TelescopeBridge::handleDeclination(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    sendResponseValue(res, m_CurrentDEC);    
}

void TelescopeBridge::handleTargetDeclination(const httplib::Request &req, httplib::Response &res)
{
    bool success = false;
    if (req.method=="PUT") {
        try
        {
            std::map<std::string, std::string> formData;
            DeviceManager::parseFormUrlEncodedBody(req.body, formData);

            // Check if required parameters exist
            if (formData.find("TargetDeclination") == formData.end())
            {
                sendResponseStatus(res, false, "Missing TargetDeclination parameter");
                return;
            }
            else {
                // Convert values to double
                double dec = std::stod(formData["TargetDeclination"]);

                if (dec<-90.0 || dec>90.0) {
                    sendResponseStatus(res, false, "Bad declination value: "+std::to_string(dec),1025); // InvalidValue exception
                    return;
                }

                auto eqTargetCoord = m_Device.getNumber("TARGET_EOD_COORD");
                if (eqTargetCoord)
                {
                    // Set target coordinates
                    INDI::PropertyNumber numberProperty(eqTargetCoord);
                    for (auto &num : numberProperty)
                    {
                        if (num.isNameMatch("DEC"))
                            num.setValue(dec);
                    }
                    // Request to send the coordinates to the device
                    requestNewNumber(numberProperty);
                    m_IsTargetDecSet = true;
                    success = true;
                }
            }
        }
        catch (const std::exception &e)
        {
            DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Failed to parse TargetDeclination request: %s", e.what());
        }
        sendResponseStatus(res, success, success ? "" : "Failed to set target declination");
    }
    else {
        // GET
        if (m_IsTargetDecSet) {
            double dec1 = 0.0;
            auto eqTargetCoord = m_Device.getNumber("TARGET_EOD_COORD");
            if (eqTargetCoord)
            {
                INDI::PropertyNumber numberProperty(eqTargetCoord);
                for (auto &num : numberProperty)
                {
                    if (num.isNameMatch("DEC")) {
                        dec1 = num.getValue();
                        success=true;
                    }
                }            
            }   
            if (success) {
                sendResponseValue(res, dec1);
            }   
            else {
                sendResponseStatus(res, false, "Failed to get target declination");
            }  
        }
        else {
            sendResponseStatus(res, false, "Target declination was not set before",1035); //InvalidOperationException
        }
    }
}

void TelescopeBridge::handleDeclinationRate(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    sendResponseValue(res, m_DeclinationRateAlpaca); 
}

void TelescopeBridge::handleRightAscension(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    sendResponseValue(res, m_CurrentRA);       
}

void TelescopeBridge::handleTargetRightAscension(const httplib::Request &req, httplib::Response &res) 
{
    bool success = false;
    if (req.method=="PUT") {
        try
        {
            std::map<std::string, std::string> formData;
            DeviceManager::parseFormUrlEncodedBody(req.body, formData);

            // Check if required parameters exist
            if (formData.find("TargetRightAscension") == formData.end())
            {
                sendResponseStatus(res, false, "Missing TargetRightAscension parameter");
                return;
            }
            else {
                // Convert values to double
                double ra = std::stod(formData["TargetRightAscension"]);

                if (ra<0.0 || ra>24.0) {
                    sendResponseStatus(res, false, "Bad rigth ascension value: "+std::to_string(ra),1025); // InvalidValue exception
                    return;
                }

                auto eqTargetCoord = m_Device.getNumber("TARGET_EOD_COORD");
                if (eqTargetCoord)
                {
                    // Set target coordinates
                    INDI::PropertyNumber numberProperty(eqTargetCoord);
                    for (auto &num : numberProperty)
                    {
                        if (num.isNameMatch("RA"))
                            num.setValue(ra);
                    }
                    // Request to send the coordinates to the device
                    requestNewNumber(numberProperty);
                    m_IsTargetRASet = true;
                    success = true;
                }
            }
        }
        catch (const std::exception &e)
        {
            DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Failed to parse TargetRightAscension request: %s", e.what());
        }
        sendResponseStatus(res, success, success ? "" : "Failed to set target right ascension");
    }
    else {
        // GET
        if (m_IsTargetRASet) {
            double ra1 = 0.0;
            auto eqTargetCoord = m_Device.getNumber("TARGET_EOD_COORD");
            if (eqTargetCoord)
            {
                INDI::PropertyNumber numberProperty(eqTargetCoord);
                for (auto &num : numberProperty)
                {
                    if (num.isNameMatch("RA")) {
                        ra1 = num.getValue();
                        success=true;
                    }
                }            
            }   
            if (success) {
                sendResponseValue(res, ra1);
            }   
            else {
                sendResponseStatus(res, false, "Failed to get target right ascension");
            }  
        }
        else {
            sendResponseStatus(res, false, "Target right ascension was not set before",1035); //InvalidOperationException            
        }
    }
}

void TelescopeBridge::handleRightAscensionRate(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    sendResponseValue(res, m_RightAscensionRateAlpaca); 
}

void TelescopeBridge::handleSideOfPier(const httplib::Request &req, httplib::Response &res)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
 
    if (req.method=="PUT") {
        try {
            bool success = false;

            if (m_Device.getProperty("TARGETPIERSIDE").isValid()) {
                // Parse form-urlencoded data from request body
                std::map<std::string, std::string> formData;
                DeviceManager::parseFormUrlEncodedBody(req.body, formData);

                // Check if required parameters exist
                if (formData.find("SideOfPier") == formData.end())
                {
                    sendResponseStatus(res, false, "Missing SideOfPier parameter");
                    return;
                }

                int pierSide = std::stoi(formData["SideOfPier"]);
                int pierTargetSideIndi=0; // Target pier auto Indi
                if (pierSide==0) {
                    // PIER_EAST in Alpaca
                    pierTargetSideIndi=2; // Target pier east Indi, pointing west                    
                }
                else if (pierSide==1) {
                    // PIER_WEST in Alpaca
                    pierTargetSideIndi=1; // Target pier west Indi, pointing east                    
                }
                            // Update target pier side
                auto targetPierSw = m_Device.getSwitch("TARGETPIERSIDE");
                if (targetPierSw)
                {
                    INDI::PropertySwitch switchProperty(targetPierSw);
                    switchProperty.reset();
                    switchProperty[pierTargetSideIndi].setState(ISS_ON);
                    // Request to send the switch to the device
                    requestNewSwitch(switchProperty);
                    success = true;
                }
                
                std::string msg="";
                if (success) {
                    if (targetPierSw && pierTargetSideIndi!=0) {
                        success = SlewToTargetAsync(msg);
                        // Reset TargetPierSide to Auto
                        if (targetPierSw[0].getState()!=ISS_ON) {
                            INDI::PropertySwitch switchProperty(targetPierSw);
                            switchProperty.reset();
                            switchProperty[0].setState(ISS_ON);
                            // Request to send the switch to the device
                            requestNewSwitch(switchProperty);
                        }
                    }
                }
                else {
                    msg="Failed to set side of pier";
                }

                sendResponseStatus(res, success, msg);
            }
            else {
                sendResponseStatus(res, false, "Cannot set pier side",1024); //PropertyNotImplemented exception
            }

        }
        catch (const std::exception &e)
        {
            DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Failed to parse SetSideOfPier request: %s", e.what());
        }
    }
    else {
        sendResponseValue(res, m_PierSide);
    }
}

 void TelescopeBridge::handleDestinationSideOfPier(const httplib::Request &req, httplib::Response &res) {
    bool success = false;
    try
    {
        // Check if required parameters exist
        if (!req.has_param("RightAscension") || !req.has_param("Declination"))
        {
            sendResponseStatus(res, false, "Missing RightAscension or Declination parameter");
            return;
        }

        // Convert values to double
        double ra = std::stod(req.get_param_value("RightAscension"));        
        double dec = std::stod(req.get_param_value("Declination")); 
        INDI_UNUSED(dec);

        double lst;
        try {
            lst=getLST();
        }
        catch (const std::runtime_error& e) {
            DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Cannot get sidereal time now: %s", e.what());
            sendResponseValue(res, -1); // Pier unknown
            return;
        }   
        
        double ha = lst - ra;
        if (ha<=-12.0) ha+=12.0;
        else if (ha>=12.0) ha-=12.0;

        if (ha<0.0) {
            sendResponseValue(res, 1); // Pier west
        }
        else if (ha>0.0) {
            sendResponseValue(res, 0); // Pier east
        }
        else {
            sendResponseValue(res, -1); // Pier unknown
        }
        return;

    }
    catch (const std::exception &e)
    {
        DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Failed to parse SetTracking request: %s", e.what());
    }

    sendResponseStatus(res, success, success ? "" : "Failed to handle DestinationSideOfPier");
 }

void TelescopeBridge::handleDeviceState(const httplib::Request &req, httplib::Response &res) {    
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    // Create a JSON array of StateValue objects
    json stateValArray = json::array();

    stateValArray.push_back(
    {
        {"Name", "Altitude"}, 
        {"Value", m_CurrentALT}
    });
    stateValArray.push_back(
    {
        {"Name", "AtHome"}, 
        {"Value", isAtHome()}
    });
    stateValArray.push_back(
    {
        {"Name", "AtPark"}, 
        {"Value", m_IsParked}
    });
    stateValArray.push_back(
    {
        {"Name", "Azimuth"}, 
        {"Value", m_CurrentAZ}
    });
    stateValArray.push_back(
    {
        {"Name", "Declination"}, 
        {"Value", m_CurrentDEC}
    });
    stateValArray.push_back(
    {
        {"Name", "IsPulseGuiding"}, 
        {"Value", m_IsPulseGuiding}
    });
    stateValArray.push_back(
    {
        {"Name", "RightAscension"}, 
        {"Value", m_CurrentRA}
    });
    stateValArray.push_back(
    {
        {"Name", "SideOfPier"}, 
        {"Value", m_PierSide}
    });
   try {
        //getLST() can raise exception
        stateValArray.push_back(
        {
            {"Name", "SiderealTime"}, 
            {"Value", getLST()}
        });
    }
    catch (const std::runtime_error& e) {}   
    stateValArray.push_back(
    {
        {"Name", "Slewing"}, 
        {"Value", m_IsMotionSlewing || m_IsEqCoordsSlewing || m_IsHoCoordsSlewing || m_IsParking  || m_IsGoingHome}
    });
    stateValArray.push_back(
    {
        {"Name", "Tracking"}, 
        {"Value", m_IsTracking}
    });
    stateValArray.push_back(
    {
        {"Name", "UTCDate"}, 
        {"Value", getUTCDate()}
    });
    stateValArray.push_back(
    {
        {"Name", "TimeStamp"}, 
        {"Value", getTimeStamp()}
    });

    // Send the response
    sendResponseValue(res, stateValArray);    
}


void TelescopeBridge::handleSlewing(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    sendResponseValue(res, m_IsMotionSlewing || m_IsEqCoordsSlewing || m_IsHoCoordsSlewing || m_IsParking  || m_IsGoingHome);
}

void TelescopeBridge::handleTracking(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    sendResponseValue(res, m_IsTracking);
}

void TelescopeBridge::handleTrackingRates(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);

    json trRatesArray = json::array();
    // fallback
    trRatesArray.push_back(0);  // Alpaca driveSidereal

    auto trackModeSw = m_Device.getSwitch("TELESCOPE_TRACK_MODE");
    if (trackModeSw)
    {
        for (auto &wvs:trackModeSw) {
            if (wvs.isNameMatch("TRACK_SIDEREAL")) {
                // already set
            } 
            else if (wvs.isNameMatch("TRACK_LUNAR")) {
                trRatesArray.push_back(1);  // Alpaca driveLunar
            } 
            else if (wvs.isNameMatch("TRACK_SOLAR")) {
                trRatesArray.push_back(2);  // Alpaca driveSolar
            } 
            else if (wvs.isNameMatch("TRACK_KING")) {
                trRatesArray.push_back(3);  // Alpaca driveKing
            } 
            // Note that Indi TRACK_CUSTOM is handled in Alpaca 
            // using driveSidereal rate and DeclinationRate and RightAscensionRate values
        }
    }           
    sendResponseValue(res, trRatesArray);    
}

void TelescopeBridge::handleTrackingRate(const httplib::Request &req, httplib::Response &res) 
{
    if (req.method=="PUT") {
        std::map<std::string, std::string> formData;
        DeviceManager::parseFormUrlEncodedBody(req.body, formData);

        // Check if required parameters exist
        if (formData.find("TrackingRate") == formData.end())
        {
            sendResponseStatus(res, false, "Missing TrackingRate parameter");
            return;
        }
        else {
            bool success = false;
            bool rate_supported=false;
            int tracking_rate = std::stoi(formData["TrackingRate"]);
            auto trackModeSw = m_Device.getSwitch("TELESCOPE_TRACK_MODE");
            if (trackModeSw)
            {
                int i=-1;
                int j=-1;
                for (auto &wvs: trackModeSw) {
                    i++;
                    if (tracking_rate == 0 && wvs.isNameMatch("TRACK_SIDEREAL")) {
                        j=i; 
                        rate_supported=true;
                        // m_DeclinationRateAlpaca can have no zero values
                        // m_RightAscensionRateAlpaca can have no zero values
                        break;
                    }
                    if (tracking_rate == 1 && wvs.isNameMatch("TRACK_LUNAR")) {
                        j=i; 
                        rate_supported=true;
                        m_DeclinationRateAlpaca=0.0;
                        m_RightAscensionRateAlpaca=0.0;
                        break;
                    }
                    if (tracking_rate == 2 && wvs.isNameMatch("TRACK_SOLAR")) {
                        j=i; 
                        rate_supported=true;
                        m_DeclinationRateAlpaca=0.0;
                        m_RightAscensionRateAlpaca=0.0;
                        break;
                    }
                    if (tracking_rate == 3 && wvs.isNameMatch("TRACK_KING")) {
                        j=i; 
                        rate_supported=true;
                        m_DeclinationRateAlpaca=0.0;
                        m_RightAscensionRateAlpaca=0.0;
                        break;
                    }                                        
                }
                if (j>=0) {
                    INDI::PropertySwitch switchProperty(trackModeSw);
                    switchProperty.reset();
                    switchProperty[j].setState(ISS_ON);
                    // Request to send the switch to the device
                    requestNewSwitch(switchProperty);
                    waitForTrackModeCompleted(j);
                    success = true;
                }
            } 
            std::string errorMessage=success ? "" : rate_supported ? "Failed to set TrackingRate" : "Tracking rate not supported: " + std::to_string(tracking_rate);
            sendResponseStatus(res, success, errorMessage, rate_supported ? 0 : 1025); // 1025 is InvalidValueException
            return;
        }
    }
    else {
        int tracking_rate = 0; // fallback, Alpaca driveSidereal
        auto trackModeSw = m_Device.getSwitch("TELESCOPE_TRACK_MODE");
        if (trackModeSw) {
            std::lock_guard<std::mutex> lock(m_Mutex);
            for (auto &wvs: trackModeSw) {
                if (wvs.isNameMatch("TRACK_SIDEREAL")) {
                    if (wvs.getState()==ISS_ON) {
                        tracking_rate=0; // Alpaca driveSidereal
                        break;
                    }
                }
                else if (wvs.isNameMatch("TRACK_LUNAR")) {
                    if (wvs.getState()==ISS_ON) {
                        tracking_rate=1; // Alpaca driveLunar
                        break;
                    }
                }
                else if (wvs.isNameMatch("TRACK_SOLAR")) {
                    if (wvs.getState()==ISS_ON) {
                        tracking_rate=2; // Alpaca driveSolar
                        break;
                    }
                }
                else if (wvs.isNameMatch("TRACK_KING")) {
                    if (wvs.getState()==ISS_ON) {
                        tracking_rate=3; // Alpaca driveKing
                        break;
                    }
                }
                else if (wvs.isNameMatch("TRACK_CUSTOM")) {
                    if (wvs.getState()==ISS_ON) {
                        tracking_rate=0; // Alpaca driveSidereal (note that Alpaca uses DeclinationRate and RightAscensionRate)
                        break;
                    }
                }
            }
            m_TrackingRateAlpaca = tracking_rate;
        }
        sendResponseValue(res, tracking_rate);
    }
}

void TelescopeBridge::handleGuideRateDeclination(const httplib::Request &req, httplib::Response &res) {
    if (req.method == "PUT") {
        std::map<std::string, std::string> formData;
        DeviceManager::parseFormUrlEncodedBody(req.body, formData);

        // Check if required parameters exist
        if (formData.find("GuideRateDeclination") == formData.end())
        {
            sendResponseStatus(res, false, "Missing GuideRateDeclination parameter");
            return;
        }
        else {
            // Convert values to double
            double rate = std::stod(formData["GuideRateDeclination"]);
            auto guideRateNmb = m_Device.getNumber("GUIDE_RATE");
            if (guideRateNmb) {
                // Set rate
                INDI::PropertyNumber numberProperty(guideRateNmb);
                for (auto &num : numberProperty)
                {
                    if (num.isNameMatch("GUIDE_RATE_NS")) {
                        double factor = 15.041067 / 3600; // sidereal speed in degrees for second
                        num.setValue(rate/factor);
                    }
                }
                // Request to send rate to the device
                requestNewNumber(numberProperty);
                sendResponseValue(res, true);
                return;
            }
        }            
        sendResponseStatus(res,false,"Cannot set declination guide rate");            
    }
    else {
        double guideRate;
        auto guideRateNmb = m_Device.getNumber("GUIDE_RATE");
        if (guideRateNmb)
        {
            for (auto &num : guideRateNmb)
            {
                if (num.isNameMatch("GUIDE_RATE_NS")) {
                    guideRate = num.getValue();
                    double factor = 15.041067 / 3600; // sidereal speed in degrees for second
                    sendResponseValue(res, guideRate*factor);
                    return;
                }
            } 
        }
        sendResponseStatus(res,false,"Cannot get declination guide rate");           
    }
}

void TelescopeBridge::handleGuideRateRightAscension(const httplib::Request &req, httplib::Response &res) {
    if (req.method == "PUT") {
        std::map<std::string, std::string> formData;
        DeviceManager::parseFormUrlEncodedBody(req.body, formData);

        // Check if required parameters exist
        if (formData.find("GuideRateRightAscension") == formData.end())
        {
            sendResponseStatus(res, false, "Missing GuideRateRightAscension parameter");
            return;
        }
        else {
            // Convert values to double
            double rate = std::stod(formData["GuideRateRightAscension"]);
            auto guideRateNmb = m_Device.getNumber("GUIDE_RATE");
            if (guideRateNmb) {
                // Set rate
                INDI::PropertyNumber numberProperty(guideRateNmb);
                for (auto &num : numberProperty)
                {
                    if (num.isNameMatch("GUIDE_RATE_WE")) {
                        double factor = 15.041067 / 3600; // sidereal speed in degrees for second
                        num.setValue(rate/factor);
                    }
                }
                // Request to send rate to the device
                requestNewNumber(numberProperty);
                sendResponseValue(res, true);
                return;
            }
        }            
        sendResponseStatus(res,false,"Cannot set right ascension guide rate");            
    }
    else {
        double guideRate;
        auto guideRateNmb = m_Device.getNumber("GUIDE_RATE");
        if (guideRateNmb)
        {
            for (auto &num : guideRateNmb)
            {
                if (num.isNameMatch("GUIDE_RATE_WE")) {
                    guideRate = num.getValue();
                    double factor = 15.041067 / 3600; // sidereal speed in degrees for second
                    sendResponseValue(res, guideRate*factor);
                    return;
                }
            } 
        }
        sendResponseStatus(res,false,"Cannot get right ascension guide rate");           
    }
}


void TelescopeBridge::handleAtPark(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    sendResponseValue(res, m_IsParked);
}

void TelescopeBridge::handleAtHome(const httplib::Request &req, httplib::Response &res) {
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    sendResponseValue(res, isAtHome());    
}

void TelescopeBridge::handleIsPulseGuiding(const httplib::Request &req, httplib::Response &res) {
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    sendResponseValue(res, m_IsPulseGuiding);    
}

// Telescope-specific actions
void TelescopeBridge::handleAbortSlew(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    if (m_IsParked) {
        sendResponseStatus(res,false,"Abort slew failed because telescope is parked",1032); // ParkException
    }
    else {
        bool success = false;
        auto abortSw = m_Device.getSwitch("TELESCOPE_ABORT_MOTION");
        if (abortSw)
        {
            INDI::PropertySwitch switchProperty(abortSw);
            switchProperty.reset();
            switchProperty[0].setState(ISS_ON);
            // Request to send the switch to the device
            requestNewSwitch(switchProperty);
            success = true;
        }

        sendResponseStatus(res, success, success ? "" : "Failed to abort slew");
    }
}

void TelescopeBridge::handlePark(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    bool success = m_IsParked;
    if (!success) {
        auto parkSw = m_Device.getSwitch("TELESCOPE_PARK");
        if (parkSw)
        {
            INDI::PropertySwitch switchProperty(parkSw);
            switchProperty.reset();
            switchProperty[0].setState(ISS_ON);
            // Request to send the switch to the device
            requestNewSwitch(switchProperty);
            m_IsParking=true;
            success = true;
        }
    }
    sendResponseStatus(res, success, success ? "" : "Failed to park telescope");
}

void TelescopeBridge::handleFindHome(const httplib::Request &req, httplib::Response &res) 
{
    INDI_UNUSED(req);
    if (m_IsParked) {
        sendResponseStatus(res,false,"Find home failed because telescope is parked",1032); // ParkException
    }
    else {
        bool success = false;
        auto homeSw = m_Device.getSwitch("TELESCOPE_HOME");
        if (homeSw)
        {
            INDI::PropertySwitch switchProperty(homeSw);
            // Search for GO WidgetViewSwitch (some drives lack FIND, but have GO)
            int i=-1;
            int j=-1;
            for(auto &wvs: homeSw) {
                j++;
                if (wvs.isNameMatch("GO")) {
                    i=j;
                    break;
                }
            }
            // Apply GO HOME action
            if (i>=0) {
                std::lock_guard<std::mutex> lock(m_Mutex);
                switchProperty.reset();
                switchProperty[i].setState(ISS_ON);
                requestNewSwitch(switchProperty);
                m_IsEqCoordsSlewing=true; // needed for isAtHome
                m_IsGoingHome=true;
                success = true;
            }
            sendResponseStatus(res, success, success ? "" : "Failed to send to home telescope");  
        }
        else {
            sendResponseStatus(res, success, success ? "" : "FindHome is not supported by telescope",1024);  // Not implemented exception
        }  
    }
}

void TelescopeBridge::handleUnpark(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    bool success = false;
    auto parkSw = m_Device.getSwitch("TELESCOPE_PARK");
    if (parkSw)
    {
        INDI::PropertySwitch switchProperty(parkSw);
        switchProperty.reset();
        switchProperty[1].setState(ISS_ON);
        // Request to send the switch to the device
        requestNewSwitch(switchProperty);
        success = true;
    }

    sendResponseStatus(res, success, success ? "" : "Failed to unpark telescope");
}

void TelescopeBridge::handleSetPark(const httplib::Request &req, httplib::Response &res) {
    INDI_UNUSED(req);
    bool success = false;
    auto parkOptionSw = m_Device.getSwitch("TELESCOPE_PARK_OPTION");
    if (parkOptionSw)
    {
        INDI::PropertySwitch switchProperty(parkOptionSw);
        // Search for PARK_CURRENT WidgetViewSwitch
        int i=-1;
        int j=-1;
        for(auto &wvs: parkOptionSw) {
            j++;
            if (wvs.isNameMatch("PARK_CURRENT")) {
                i=j;
                break;
            }
        }
        // Apply PARK_CURRENT action
        if (i>=0) {
            switchProperty.reset();
            switchProperty[i].setState(ISS_ON);
            requestNewSwitch(switchProperty);
            success = true;
        }
    }

    sendResponseStatus(res, success, success ? "" : "Failed to set park position for telescope");      
}

std::string TelescopeBridge::getUTCDate() {

    std::string utc_alpaca; 

    // Fallback to now as security
    // Get current system time
    auto now = std::chrono::system_clock::now();
    std::time_t now_c = std::chrono::system_clock::to_time_t(now);
    // Convert to UTC tm struct safely
    std::tm utc_tm;
    #if defined(_MSC_VER)
        gmtime_s(&utc_tm, &now_c); // Windows safe version
    #else
        gmtime_r(&now_c, &utc_tm); // POSIX safe version
    #endif
    // Format into string stream
    std::ostringstream oss;
    oss << std::put_time(&utc_tm, "%Y-%m-%dT%H:%M:%SZ");
    utc_alpaca = oss.str();        

    auto utcTxt = m_Device.getText("TIME_UTC");
    if (utcTxt) {
        for(auto &wvt: utcTxt) {
            if (wvt.isNameMatch("UTC")) {
                std::string utc_indi = wvt.getText(); // like 2026-05-22T22:09:28+00:00             
                size_t pos = utc_indi.rfind("+00:00"); // Find the offset at the end   
                if (pos != std::string::npos) {
                    // Replace 6 characters starting at 'pos' with "Z"
                    utc_alpaca=utc_indi.replace(pos, 6, "Z");
                }           
                else {
                    utc_alpaca = utc_indi;
                    if (utc_alpaca.back() != 'Z') {
                        utc_alpaca.push_back('Z');
                    }
                }    
                break;
            }
        }
    }

    return utc_alpaca;
}

std::string TelescopeBridge::getTimeStamp() {
    auto now = std::chrono::system_clock::now();

    // Seconds component
    auto now_sec = std::chrono::time_point_cast<std::chrono::seconds>(now);
    std::time_t time_t_now = std::chrono::system_clock::to_time_t(now_sec);

    // Remaining milliseconds (0..999)
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - now_sec);

    std::tm gm_tm;
#if defined(_WIN32)
    gmtime_s(&gm_tm, &time_t_now);
#else
    gmtime_r(&time_t_now, &gm_tm);
#endif

    std::ostringstream ss;
    ss << std::put_time(&gm_tm, "%Y-%m-%dT%H:%M:%S")
       << '.' 
       << std::setfill('0') << std::setw(3) << ms.count() 
       << 'Z';

    return ss.str();    
}

void TelescopeBridge::handleUTCDate(const httplib::Request &req, httplib::Response &res) {
    INDI_UNUSED(req);
    std::string utc_alpaca;
    if ( m_Device.getNumber("TIME_LST").isValid() && m_AlpacaUTC!="" ) {
        utc_alpaca = m_AlpacaUTC;
    }
    else {
        utc_alpaca=getUTCDate();
    }
    sendResponseValue(res,utc_alpaca);
}

void TelescopeBridge::handleSiderealTime(const httplib::Request &req, httplib::Response &res) {
    INDI_UNUSED(req);
    try {
        double lst_alpaca=getLST();
        sendResponseValue(res,lst_alpaca); 
    }
    catch (const std::runtime_error& e) {
        sendResponseValue(res, 0.0, false, std::string(e.what()));
    }
}

void TelescopeBridge::handleSlewToCoordinates(const httplib::Request &req, httplib::Response &res) {
    handleSlewToCoordinatesRequest(res, req, false);
}

void TelescopeBridge::handleSlewToCoordinatesAsync(const httplib::Request &req, httplib::Response &res)
{
    handleSlewToCoordinatesRequest(res, req, true);
}

void TelescopeBridge::handleSlewToCoordinatesRequest(httplib::Response &res, const httplib::Request &req, bool asyncMode)
{
    if (m_IsParked)
    {
        sendResponseStatus(res, false, "Cannot slew to coordinates when telescope is parked", 1032); // ParkException
    }
    else
    {
        bool success = false;
        try
        {
            // Parse form-urlencoded data from request body
            std::map<std::string, std::string> formData;
            DeviceManager::parseFormUrlEncodedBody(req.body, formData);

            // Check if required parameters exist
            if (formData.find("RightAscension") == formData.end() || formData.find("Declination") == formData.end())
            {
                sendResponseStatus(res, false, "Missing RightAscension or Declination parameter");
                return;
            }

            // Convert values to double
            double ra = std::stod(formData["RightAscension"]);
            double dec = std::stod(formData["Declination"]);

            if (ra < 0.0 || ra > 24.0)
            {
                sendResponseStatus(res, false, "Bad rigth ascension value: " + std::to_string(ra), 1025); // InvalidValue exception
                return;
            }

            if (dec < -90.0 || dec > 90.0)
            {
                sendResponseStatus(res, false, "Bad declination value: " + std::to_string(dec), 1025); // InvalidValue exception
                return;
            }

            success = SlewToCoordinatesAsync(ra, dec);

            if (success && !asyncMode) {  
                auto startTime = std::chrono::steady_clock::now();
                const auto timeout = std::chrono::seconds(90);              
                while (true) {
                    // Wait
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    if (std::chrono::steady_clock::now() - startTime > timeout) {
                        sendResponseStatus(res, false, "Timeout to slew to coordinates");
                        return;
                    }
                    {
                        std::lock_guard<std::mutex> lock(m_Mutex);
                        if (!m_IsEqCoordsSlewing) {
                            break; // Slew completed successfully
                        }                        
                    }
                } 
            }

        }
        catch (const std::exception &e)
        {
            DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Failed to parse SlewToCoordinatesAsync request: %s", e.what());
        }
        sendResponseStatus(res, success, success ? "" : "Failed to slew to coordinates");
    }
}

bool TelescopeBridge::SlewToCoordinatesAsync(double ra, double dec) 
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    bool success = false; 

    auto coordSet = m_Device.getSwitch("ON_COORD_SET");
    auto eqCoord = m_Device.getNumber("EQUATORIAL_EOD_COORD");
    if (coordSet && eqCoord)
    {
        // Update target coordinates
        auto eqTargetCoord = m_Device.getNumber("TARGET_EOD_COORD");
        if (eqTargetCoord)
        {
            INDI::PropertyNumber numberProperty(eqTargetCoord);
            for (auto &num : numberProperty)
            {
                if (num.isNameMatch("RA"))
                {
                    num.setValue(ra);
                    m_IsTargetRASet = true;
                }
                else if (num.isNameMatch("DEC"))
                {
                    num.setValue(dec);
                    m_IsTargetDecSet = true;
                }
            }
            // Request to send the coordinates to the device
            requestNewNumber(numberProperty);
        }

        // Set to TRACK mode
        INDI::PropertySwitch switchProperty(coordSet);
        switchProperty.reset();
        switchProperty[0].setState(ISS_ON);
        // Request to send the switch to the device
        requestNewSwitch(switchProperty);

        // Set coordinates
        INDI::PropertyNumber numberProperty(eqCoord);
        for (auto &num : numberProperty)
        {
            if (num.isNameMatch("RA"))
                num.setValue(ra);
            else if (num.isNameMatch("DEC"))
                num.setValue(dec);
        }
        // Request to send the coordinates to the device
        requestNewNumber(numberProperty);
        m_IsEqCoordsSlewing = true;

        success = true;
    }
    
    return success;
}

void TelescopeBridge::handleSlewToTarget(const httplib::Request &req, httplib::Response &res) {
    handleSlewToTargetRequest(req,res,false);
}

void TelescopeBridge::handleSlewToTargetAsync(const httplib::Request &req, httplib::Response &res) {
    handleSlewToTargetRequest(req,res,true);
}

void TelescopeBridge::handleSlewToTargetRequest(const httplib::Request &req, httplib::Response &res, bool asyncMode) {
    if (m_IsParked) {
        sendResponseStatus(res,false,"Cannot slew to target when telescope is parked",1032); // ParkException
    }   
    else {
        INDI_UNUSED(req);
        std::string msg="";

        bool success = SlewToTargetAsync(msg);

        if (success && !asyncMode) {  
            auto startTime = std::chrono::steady_clock::now();
            const auto timeout = std::chrono::seconds(90);              
            while (true) {
                // Wait
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                if (std::chrono::steady_clock::now() - startTime > timeout) {
                    sendResponseStatus(res, false, "Timeout to slew to target");
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(m_Mutex);
                    if (!m_IsEqCoordsSlewing) {
                        break; // Slew completed successfully
                    }                        
                }
            } 
        }        

        sendResponseStatus(res, success, msg);
    }    
}

bool TelescopeBridge::SlewToTargetAsync(std::string &msg)
{
    int successlevel = 0;
    double ra = 0.0, dec = 0.0;

    auto eqTargetCoord = m_Device.getNumber("TARGET_EOD_COORD");
    if (eqTargetCoord)
    {
        INDI::PropertyNumber numberProperty(eqTargetCoord);
        for (auto &num : numberProperty)
        {
            if (num.isNameMatch("RA"))
            {
                ra = num.getValue();
                successlevel++;
            }
            else if (num.isNameMatch("DEC"))
            {
                dec = num.getValue();
                successlevel++;
            }
        }
    }

    if (successlevel == 2)
    {

        bool success = false;
        auto coordSet = m_Device.getSwitch("ON_COORD_SET");
        auto eqCoord = m_Device.getNumber("EQUATORIAL_EOD_COORD");
        if (coordSet && eqCoord)
        {
        
            // Set to TRACK mode
            INDI::PropertySwitch switchProperty(coordSet);
            switchProperty.reset();
            switchProperty[0].setState(ISS_ON);
            // Request to send the switch to the device
            requestNewSwitch(switchProperty);

            // Set coordinates
            INDI::PropertyNumber numberProperty(eqCoord);
            for (auto &num : numberProperty)
            {
                if (num.isNameMatch("RA"))
                    num.setValue(ra);
                else if (num.isNameMatch("DEC"))
                    num.setValue(dec);
            }
            // Request to send the coordinates to the device
            requestNewNumber(numberProperty);
            m_IsEqCoordsSlewing = true;

            success = true;
        }
        if (!success) msg="Failed to slew to target";
        return success;
    }
    else
    {
        msg = "Failed to get target right ascension or target declination";
        return false;
    }
    return false;
}

void TelescopeBridge::handleSyncToCoordinates(const httplib::Request &req, httplib::Response &res)
{
    if (m_IsParked) {
        sendResponseStatus(res,false,"Cannot sync to coordinates when telescope is parked",1032); // ParkException
    }   
    else {
        bool success = false;
        std::string failMessage="";
        try
        {
            // Parse form-urlencoded data from request body
            std::map<std::string, std::string> formData;
            DeviceManager::parseFormUrlEncodedBody(req.body, formData);

            // Check if required parameters exist
            if (formData.find("RightAscension") == formData.end() || formData.find("Declination") == formData.end())
            {
                sendResponseStatus(res, false, "Missing RightAscension or Declination parameter");
                return;
            }

            // Convert values to double
            double ra = std::stod(formData["RightAscension"]);
            double dec = std::stod(formData["Declination"]);

            if (ra<0.0 || ra>24.0) {
                sendResponseStatus(res, false, "Bad rigth ascension value: "+std::to_string(ra),1025); // InvalidValue exception
                return;
            }

            if (dec<-90.0 || dec>90.0) {
                sendResponseStatus(res, false, "Bad declination value: "+std::to_string(dec),1025); // InvalidValue exception
                return;
            }

            // Check for ALIGNSYNCMODE swith (EQMod uses it)
            // and set ALIGNSTANDARDSYNC instead of APPENDSTANDARDSYNC
            auto alignSyncModeSw = m_Device.getSwitch("ALIGNSYNCMODE");
            if (alignSyncModeSw) {
                INDI::PropertySwitch switchProperty(alignSyncModeSw);
                switchProperty.reset();
                switchProperty[0].setState(ISS_ON);
                // Request to send the switch to the device
                requestNewSwitch(switchProperty);
            }

            // Update target coordinates
            auto eqTargetCoord = m_Device.getNumber("TARGET_EOD_COORD");
            if (eqTargetCoord)
            {
                std::lock_guard<std::mutex> lock(m_Mutex);
                INDI::PropertyNumber numberProperty(eqTargetCoord);
                for (auto &num : numberProperty)
                {
                    if (num.isNameMatch("RA")) {
                        num.setValue(ra);       
                        m_IsTargetRASet=true;                     
                    }                                                         
                    else if (num.isNameMatch("DEC")) {
                        num.setValue(dec);
                        m_IsTargetDecSet = true;
                    }
                        
                }
                // Request to send the coordinates to the device
                requestNewNumber(numberProperty);
            } 

            auto coordSet = m_Device.getSwitch("ON_COORD_SET");
            auto eqCoord = m_Device.getNumber("EQUATORIAL_EOD_COORD");
            if (coordSet && eqCoord)
            {
                std::lock_guard<std::mutex> lock(m_Mutex);
                
                // Set to SYNC mode
                INDI::PropertySwitch switchProperty(coordSet);
                switchProperty.reset();
                switchProperty[2].setState(ISS_ON);
                // Request to send the switch to the device
                requestNewSwitch(switchProperty);

                // Set coordinates
                INDI::PropertyNumber numberProperty(eqCoord);
                for (auto &num : numberProperty)
                {
                    if (num.isNameMatch("RA")) {
                        num.setValue(ra);
                    }                        
                    else if (num.isNameMatch("DEC")) {
                        num.setValue(dec);
                    }
                }

                // Request to send the coordinates to the device
                requestNewNumber(numberProperty);          
                success = true;
            }

            if (success) {
                // wait for sync end
                auto startTime = std::chrono::steady_clock::now();
                const auto timeout = std::chrono::seconds(5); 
                double check_CurrentRA=-ra, check_CurrentDEC=-dec; // init with fake val             
                while (success) {
                    // Wait
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    if (std::chrono::steady_clock::now() - startTime > timeout) {
                        //break; // temp
                        success=false;
                        failMessage="Timeout to sync to coordinates";
                    }
                    else {
                        std::lock_guard<std::mutex> lock(m_Mutex);
                        auto eqCoordFast = m_Device.getNumber("EQUATORIAL_EOD_COORD");
                        if (eqCoordFast) {
                            double eps = 0.002; // 7.5 arcseconds
                            for (auto &num : eqCoordFast)
                            {
                                if (num.isNameMatch("RA")) {                
                                    check_CurrentRA = num.getValue();
                                }
                                else if (num.isNameMatch("DEC")) {              
                                    check_CurrentDEC = num.getValue();            
                                }
                            }
                            if (std::abs(ra-check_CurrentRA)<eps && std::abs(dec-check_CurrentDEC)<eps) {
                                break; // Sync completed
                            }
                        }
                    }
                } 
            }

        }
        catch (const std::exception &e)
        {
            DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Failed to parse SyncToCoordinates request: %s", e.what());
        }

        sendResponseStatus(res, success, success ? "" : "Failed to sync to coordinates" + (failMessage=="" ? "" : ", " + failMessage));
    }
}

void TelescopeBridge::handleSyncToTarget(const httplib::Request &req, httplib::Response &res) 
{
    if (m_IsParked) {
        sendResponseStatus(res,false,"Cannot sync to target when telescope is parked",1032); // ParkException
    }   
    else {

        INDI_UNUSED(req);
        int successlevel=0;
        double ra=0.0, dec=0.0;

        auto eqTargetCoord = m_Device.getNumber("TARGET_EOD_COORD");
        if (eqTargetCoord)
        {
            INDI::PropertyNumber numberProperty(eqTargetCoord);
            for (auto &num : numberProperty)
            {
                if (num.isNameMatch("RA")) {
                    ra = num.getValue();
                    successlevel++;
                }
                else if (num.isNameMatch("DEC")) {
                    dec = num.getValue();
                    successlevel++;
                }
            }            
        }   
        
        if (successlevel==2) {

            bool success = false;
            std::string failMessage="";

            // Check for ALIGNSYNCMODE swith (EQMod uses it)
            // and set ALIGNSTANDARDSYNC instead of APPENDSTANDARDSYNC
            auto alignSyncModeSw = m_Device.getSwitch("ALIGNSYNCMODE");
            if (alignSyncModeSw) {
                INDI::PropertySwitch switchProperty(alignSyncModeSw);
                switchProperty.reset();
                switchProperty[0].setState(ISS_ON);
                // Request to send the switch to the device
                requestNewSwitch(switchProperty);
            }

            auto coordSet = m_Device.getSwitch("ON_COORD_SET");
            auto eqCoord = m_Device.getNumber("EQUATORIAL_EOD_COORD");
            if (coordSet && eqCoord)
            {
                std::lock_guard<std::mutex> lock(m_Mutex);
               
                // Set to SYNC mode
                INDI::PropertySwitch switchProperty(coordSet);
                switchProperty.reset();
                switchProperty[2].setState(ISS_ON);
                // Request to send the switch to the device
                requestNewSwitch(switchProperty);

                // Set coordinates                
                INDI::PropertyNumber numberProperty(eqCoord);
                for (auto &num : numberProperty)
                {
                    if (num.isNameMatch("RA")) {
                        num.setValue(ra);
                    }
                        
                    else if (num.isNameMatch("DEC")) {
                        num.setValue(dec);
                    }
                        
                }
                // Request to send the coordinates to the device
                requestNewNumber(numberProperty);
                success = true; 
            }

            if (success) {
                // wait for sync end
                auto startTime = std::chrono::steady_clock::now();
                const auto timeout = std::chrono::seconds(5);     
                double check_CurrentRA=-ra, check_CurrentDEC=-dec; // init with fake val         
                while (success) {
                    // Wait
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    if (std::chrono::steady_clock::now() - startTime > timeout) {
                        //break; // temp
                        success=false;
                        failMessage="Timeout to sync to target";
                    }
                    else {
                        std::lock_guard<std::mutex> lock(m_Mutex);
                        auto eqCoordFast = m_Device.getNumber("EQUATORIAL_EOD_COORD");
                        if (eqCoordFast) {
                            double eps = 0.002; // 7.5 arcseconds
                            for (auto &num : eqCoordFast)
                            {
                                if (num.isNameMatch("RA")) {                
                                    check_CurrentRA = num.getValue();
                                }
                                else if (num.isNameMatch("DEC")) {              
                                    check_CurrentDEC = num.getValue();            
                                }
                            }
                            if (std::abs(ra-check_CurrentRA)<eps && std::abs(dec-check_CurrentDEC)<eps) {
                                break; // Sync completed
                            }
                        }
                    }
                }         

            }

            sendResponseStatus(res, success, success ? "" : "Failed to sync to target" + (failMessage=="" ? "" : ", " + failMessage));
        }   
        else {
            sendResponseStatus(res, false, "Failed to get target right ascension or target declination");
        }  

    }


}

void TelescopeBridge::handleSlewToAltAz(const httplib::Request &req, httplib::Response &res) {
    INDI_UNUSED(req);
    sendResponseStatus(res,false,"Can only slew to altitude and azimuth async",1024); // NotImplementedException, see Telescope V4 Alpaca specifications
}

void TelescopeBridge::handleSlewToAltAzAsync(const httplib::Request &req, httplib::Response &res)
{
    std::lock_guard<std::mutex> lock(m_Mutex);   
    
    sendResponseStatus(res,false,"Cannot slew to altitude and azimuth (read only values)",1024); // NotImplementedException  
    return;    

    if (m_IsParked) {
        sendResponseStatus(res,false,"Cannot slew to altitude and azimuth when telescope is parked",1032); // ParkException
    }   
    else {
            bool success = false;
            try
            {
                // Parse form-urlencoded data from request body
                std::map<std::string, std::string> formData;
                DeviceManager::parseFormUrlEncodedBody(req.body, formData);

                // Check if required parameters exist
                if (formData.find("Azimuth") == formData.end() || formData.find("Altitude") == formData.end())
                {
                    sendResponseStatus(res, false, "Missing Azimuth or Altitude parameter");
                    return;
                }

                // Convert values to double
                double az = std::stod(formData["Azimuth"]);
                double alt = std::stod(formData["Altitude"]);

                // if (ra<0.0 || ra>24.0) {
                //     sendResponseStatus(res, false, "Bad rigth ascension value: "+std::to_string(ra),1025); // InvalidValue exception
                //     return;
                // }

                // if (dec<-90.0 || dec>90.0) {
                //     sendResponseStatus(res, false, "Bad declination value: "+std::to_string(dec),1025); // InvalidValue exception
                //     return;
                // }

                auto hoCoord = m_Device.getNumber("HORIZONTAL_COORD");
                if (hoCoord)
                {

                    // Set coordinates                
                    INDI::PropertyNumber numberProperty(hoCoord);
                    for (auto &num : numberProperty)
                    {
                        if (num.isNameMatch("AZ"))
                            num.setValue(az);
                        else if (num.isNameMatch("ALT"))
                            num.setValue(alt);
                    }
                    // Request to send the coordinates to the device
                    requestNewNumber(numberProperty);
                    m_IsHoCoordsSlewing=true;
                    success = true;


                }
            }
            catch (const std::exception &e)
            {
                DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Failed to parse SlewToAltAzAsync request: %s", e.what());
            }
            sendResponseStatus(res, success, success ? "" : "Failed to slew to horizontal coordinates");
    } 
}


void TelescopeBridge::handlePulseGuide(const httplib::Request &req, httplib::Response &res)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    if (m_IsParked) {
        sendResponseStatus(res,false,"Pulse guide failed because telescope is parked",1032); // ParkException
    }    
    else if(!m_IsTracking) {
        sendResponseStatus(res,false,"Pulse guide failed because telescope is not tracking",1035); // InvalidOperationException
    }
    else if(m_IsMotionSlewing || m_IsEqCoordsSlewing || m_IsHoCoordsSlewing || m_IsParking  || m_IsGoingHome) {
        sendResponseStatus(res,false,"Pulse guide failed because telescope is slewing",1035); // InvalidOperationException
    }
    else {        
        bool success = false;
        try
        {
            // Parse form-urlencoded data from request body
            std::map<std::string, std::string> formData;
            DeviceManager::parseFormUrlEncodedBody(req.body, formData);

            // Check if required parameters exist
            if (formData.find("Direction") == formData.end() || formData.find("Duration") == formData.end())
            {
                sendResponseStatus(res, false, "Missing Direction or Duration parameter");
                return;
            }

            // Convert values to integers
            int direction = std::stoi(formData["Direction"]);
            int duration = std::stoi(formData["Duration"]);

            // Direction: 0=North, 1=South, 2=East, 3=West
            if (direction == 0 || direction == 1)
            {
                auto guideNS = m_Device.getNumber("TELESCOPE_TIMED_GUIDE_NS");
                if (guideNS)
                {
                    INDI::PropertyNumber numberProperty(guideNS);
                    numberProperty[direction==0 ? 0 :1].setValue(duration);
                    // Request to send the guide command to the device
                    requestNewNumber(numberProperty);
                    m_IsPulseGuiding=true;
                    success = true;
                }
            }
            else if (direction == 2 || direction == 3)
            {
                auto guideWE = m_Device.getNumber("TELESCOPE_TIMED_GUIDE_WE");
                if (guideWE)
                {
                    INDI::PropertyNumber numberProperty(guideWE);
                    numberProperty[direction==2 ? 1 :0].setValue(duration);
                    // Request to send the guide command to the device
                    requestNewNumber(numberProperty);
                    m_IsPulseGuiding=true;
                    success = true;
                }
            }
        }
        catch (const std::exception &e)
        {
            DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Failed to parse PulseGuide request: %s", e.what());
        }
        sendResponseStatus(res, success, success ? "" : "Failed to pulse guide");
    }
}

void TelescopeBridge::handleMoveAxis(const httplib::Request &req, httplib::Response &res)
{
    bool success = false;
    std::lock_guard<std::mutex> lock(m_Mutex);
    try
    {
        // Parse form-urlencoded data from request body
        std::map<std::string, std::string> formData;
        DeviceManager::parseFormUrlEncodedBody(req.body, formData);

        // Check if required parameters exist
        if (formData.find("Axis") == formData.end() || formData.find("Rate") == formData.end())
        {
            sendResponseStatus(res, false, "Missing Axis or Rate parameter");
            return;
        }

        // Convert values
        int axis = std::stoi(formData["Axis"]);
        double rate = std::stod(formData["Rate"]);

        // Check for invalid rates on primary and secondary axes      
        if (axis==0 || axis==1) {
            if ( (rate!=0.0) && (std::abs(rate)<kAxisRateMin || std::abs(rate)>kAxisRateMax) ) {
                sendResponseStatus(res,false,"Axis rate is not valid: "+std::to_string(rate), 1025); // InvalidValueException
                return;
            }
        }


        // Get the slew rate property
        auto slewRateSP = m_Device.getSwitch("TELESCOPE_SLEW_RATE");

        // Try to set an appropriate slew rate based on the magnitude of the rate
        // Only if we can determine a good conversion
        if (slewRateSP)
        {
            INDI::PropertySwitch slewRateProperty(slewRateSP);
            int numRates = slewRateProperty.count();

            // Only attempt to set slew rate if we have a non-zero rate
            if (numRates > 0 && std::fabs(rate) > 0)
            {
                // The sidereal rate is approximately 0.004178 degrees/second
                const double SIDEREAL_RATE_DEG_SEC = 0.004178;

                // Calculate how many times the sidereal rate this is
                double rateMultiple = std::fabs(rate) / SIDEREAL_RATE_DEG_SEC;

                // Try to find the best matching slew rate
                int bestRateIndex = -1;
                double bestRateDiff = std::numeric_limits<double>::max();

                // First, try to extract rate multiples from the labels (e.g., "200x", "400x", etc.)
                std::vector<double> rateMultiples;
                rateMultiples.resize(numRates, 0);
                bool hasExplicitMultiples = false;

                for (int i = 0; i < numRates; i++)
                {
                    std::string label = slewRateProperty[i].getLabel();
                    // Look for patterns like "200x" or "400x" in the label
                    std::size_t xPos = label.find('x');
                    if (xPos != std::string::npos && xPos > 0)
                    {
                        // Try to extract the number before the 'x'
                        std::string numStr = label.substr(0, xPos);
                        // Remove any non-numeric characters
                        numStr.erase(std::remove_if(numStr.begin(), numStr.end(),
                                                    [](char c)
                        {
                            return !std::isdigit(c);
                        }),
                        numStr.end());

                        if (!numStr.empty())
                        {
                            try
                            {
                                double multiple = std::stod(numStr);
                                rateMultiples[i] = multiple;
                                hasExplicitMultiples = true;

                                // Calculate how close this rate is to our target
                                double diff = std::fabs(multiple - rateMultiple);
                                if (diff < bestRateDiff)
                                {
                                    bestRateDiff = diff;
                                    bestRateIndex = i;
                                }

                                DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_DEBUG,
                                             "Found slew rate multiple in label: %s = %.0fx",
                                             label.c_str(), multiple);
                            }
                            catch (const std::exception &e)
                            {
                                // Failed to convert to number, ignore this label
                            }
                        }
                    }
                }

                // If we couldn't extract multiples from labels, use our default mapping
                if (!hasExplicitMultiples)
                {
                    // Common slew rate multiples for different mounts
                    // Guide: ~1x, Centering: ~8x, Find: ~16x, Max: ~64x or higher
                    // These are approximate and vary by mount

                    // Select appropriate slew rate based on the multiple
                    if (rateMultiple <= 2)
                        bestRateIndex = 0; // Guide rate (slowest)
                    else if (rateMultiple <= 10)
                        bestRateIndex = std::min(1, numRates - 1); // Centering rate
                    else if (rateMultiple <= 30)
                        bestRateIndex = std::min(2, numRates - 1); // Find rate
                    else
                        bestRateIndex = numRates - 1; // Max rate (fastest)

                    DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_DEBUG,
                                 "Using default slew rate mapping for %.1fx sidereal", rateMultiple);
                }

                // Only set the slew rate if we determined a valid index
                if (bestRateIndex >= 0)
                {
                    slewRateProperty.reset();
                    slewRateProperty[bestRateIndex].setState(ISS_ON);
                    requestNewSwitch(slewRateProperty);

                    DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_DEBUG,
                                 "Setting slew rate to index %d (%s) for rate %.4f deg/sec (%.1fx sidereal)",
                                 bestRateIndex, slewRateProperty[bestRateIndex].getLabel(),
                                 std::fabs(rate), rateMultiple);
                }
            }
        }

        // Axis: 0=Primary (RA/AZ), 1=Secondary (DEC/ALT), 2=Tertiary
        if (axis == 0)
        {
            if (m_IsParked) {
                sendResponseStatus(res,false,"Cannot move primary axis when telescope is parked",1032); // ParkException
                return;
            }          
            else {
                
                auto motionWE = m_Device.getSwitch("TELESCOPE_MOTION_WE");
                if (motionWE)
                {
                    INDI::PropertySwitch switchProperty(motionWE);
                    switchProperty.reset();
                    if (rate > 0) {
                        switchProperty[0].setState(ISS_ON); // West
                        m_IsMotionSlewing=true;
                    }
                    else if (rate < 0) {
                        switchProperty[1].setState(ISS_ON); // East
                        m_IsMotionSlewing=true;
                    }
                    else
                    {
                        // If rate is 0, stop motion
                        switchProperty[0].setState(ISS_OFF);
                        switchProperty[1].setState(ISS_OFF);
                        m_IsMotionSlewing=false;
                    }
                    // Request to send the switch to the device
                    requestNewSwitch(switchProperty);
                    success = true;
                }
            }  
        }
        else if (axis == 1)
        {
            if (m_IsParked) {
                sendResponseStatus(res,false,"Cannot move secondary axis when telescope is parked",1032); // ParkException
                return;
            }
            else {
                auto motionNS = m_Device.getSwitch("TELESCOPE_MOTION_NS");
                if (motionNS)
                {
                    INDI::PropertySwitch switchProperty(motionNS);
                    switchProperty.reset();
                    if (rate > 0) {
                        switchProperty[0].setState(ISS_ON); // North
                        m_IsMotionSlewing=true;
                    }
                    else if (rate < 0) {
                        switchProperty[1].setState(ISS_ON); // South
                        m_IsMotionSlewing=true;
                    }
                    else
                    {
                        // If rate is 0, stop motion
                        switchProperty[0].setState(ISS_OFF);
                        switchProperty[1].setState(ISS_OFF);
                        m_IsMotionSlewing=false;
                    }
                    // Request to send the switch to the device
                    requestNewSwitch(switchProperty);
                    success = true;
                }
            }
        }
        else if (axis == 2){
            sendResponseStatus(res,false,"Cannot move tertiary axis",1025); // InvalidValueException
            return;
        }
        else {
            sendResponseStatus(res,false,"Cannot move axis "+std::to_string(axis),1025); // InvalidValueException
            return;
        }
    }
    catch (const std::exception &e)
    {
        DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Failed to parse MoveAxis request: %s", e.what());
    }

    sendResponseStatus(res, success, success ? "" : "Failed to move axis");
}

void TelescopeBridge::handleAxisRates(const httplib::Request &req, httplib::Response &res)
{
    try
    {
        // Check if the Axis parameter exists in the query
        auto axisIt = req.params.find("Axis");
        if (axisIt == req.params.end())
        {
            sendResponseValue(res, json::array(), false, "Missing Axis parameter");
            return;
        }

        // Convert Axis value to int
        int axis = std::stoi(axisIt->second);

        // Validate axis value (0 = Primary/RA/AZ, 1 = Secondary/DEC/ALT, 2 = Tertiary)
        if (axis < 0 || axis > 2)
        {
            sendResponseStatus(res,false,"Invalid Axis value. Must be 0 (Primary/RA/AZ) or 1 (Secondary/DEC/ALT) or 2 (Tertiary)",1025); // InvalidValue Exception
            return;
        }

        // Create a JSON array of rate objects
        json ratesArray = json::array();

        if (axis==0 || axis==1) {
            // 1x to 800x sidereal
            // hardcoded for now
            ratesArray.push_back(
            {
                {"Minimum", kAxisRateMin}, // degrees/sec
                {"Maximum", kAxisRateMax}
            });
        } 

        // Send the response
        sendResponseValue(res, ratesArray);
    }
    catch (const std::exception &e)
    {
        DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Failed to process AxisRates request: %s", e.what());
        sendResponseValue(res, json::array(), false, std::string("Error processing request: ") + e.what());
    }
}

void TelescopeBridge::handleSetTracking(const httplib::Request &req, httplib::Response &res)
{
    bool success = false;
    try
    {
        // Parse form-urlencoded data from request body
        std::map<std::string, std::string> formData;
        DeviceManager::parseFormUrlEncodedBody(req.body, formData);

        // Check if required parameters exist
        if (formData.find("Tracking") == formData.end())
        {
            sendResponseStatus(res, false, "Missing Tracking parameter");
            return;
        }

        // Convert Tracking value to bool
        bool tracking = (formData["Tracking"] == "True" || formData["Tracking"] == "true" ||
                         formData["Tracking"] == "1");

        if (tracking && m_IsParked) {
            sendResponseStatus(res, false, "Cannot set tracking when telescope is parked",1032);  // ParkedException            
            return;
        }
            
        auto trackState = m_Device.getSwitch("TELESCOPE_TRACK_STATE");
        if (trackState)
        {
            INDI::PropertySwitch switchProperty(trackState);
            switchProperty.reset();
            switchProperty[tracking ? 0 : 1].setState(ISS_ON);
            // Request to send the switch to the device
            requestNewSwitch(switchProperty);
            waitForTrackingCompleted(tracking);
            success = true;
        }
    }
    catch (const std::exception &e)
    {
        DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Failed to parse SetTracking request: %s", e.what());
    }

    sendResponseStatus(res, success, success ? "" : "Failed to set tracking state");
}

void TelescopeBridge::handleSetUTCDate(const httplib::Request &req, httplib::Response &res) {
    bool success = false;
    try
    {
        // Parse form-urlencoded data from request body
        std::map<std::string, std::string> formData;
        DeviceManager::parseFormUrlEncodedBody(req.body, formData);

        // Check if required parameters exist
        if (formData.find("UTCDate") == formData.end())
        {
            sendResponseStatus(res, false, "Missing UTCDate parameter");
            return;
        }

        std::string utc_alpaca = formData["UTCDate"];
        m_AlpacaUTC = utc_alpaca;

        if (m_Device.getNumber("TIME_LST").isValid()) {

            // We don't set UTC to INDI
            // because it can change LST computation!
            // (Indi EqMod driver does this!)
            success=true;
        }
        else {
            auto utcTxt = m_Device.getText("TIME_UTC");
            if (utcTxt)
            {
                std::string utc_indi="";
                if (!utc_alpaca.empty()) {
                    std::tm tm = {};
                    std::istringstream iss(utc_alpaca);
                    
                    // std::get_time automatically parses the date/time and stops at the '.' (or 'Z')
                    iss >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%S");

                    // Convert the datetime structure back into a clean second-precision string
                    std::ostringstream oss;
                    oss << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
                    utc_indi = oss.str();
                }          
                if (!utc_indi.empty()) {
                    INDI::PropertyText textProperty(utcTxt);
                    textProperty[0].setText(utc_indi);
                    // Request to send the text to the device
                    requestNewText(textProperty);                  
                    success = true;
                }
            }
        }
    }
    catch (const std::exception &e)
    {
        DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Failed to parse UTCDate request: %s", e.what());
    }

    sendResponseStatus(res, success, success ? "" : "Failed to set tracking state");
}

void TelescopeBridge::handleSetRightAscensionRate(const httplib::Request &req, httplib::Response &res)
{
    bool success = false;
    try
    {
        // Parse form-urlencoded data from request body
        std::map<std::string, std::string> formData;
        DeviceManager::parseFormUrlEncodedBody(req.body, formData);

        // Check if required parameters exist
        if (formData.find("RightAscensionRate") == formData.end())
        {
            sendResponseStatus(res, false, "Missing RightAscensionRate parameter");
            return;
        }
        
        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            if (m_TrackingRateAlpaca!=0) {                
                sendResponseStatus(res, false, "Right ascension rate can be set only in sidereal tracking mode",1035);  // InvalidOperationException
                return;
            }   
        }

        // Convert RightAscensionRate value to double
        double raRate = std::stod(formData["RightAscensionRate"]);

        // Set Tracking mode to CUSTOM, if it SIDEREAL, do not set it if it is already CUSTOM, throw exception otherwise (lunar and solar tracking)   
        auto trackModeSw = m_Device.getSwitch("TELESCOPE_TRACK_MODE");
        if (trackModeSw) {

            bool doSetCustomTrack = false;
            int j0=-1;
            for (auto &wvs0 :trackModeSw) {
                j0++;
                INDI::PropertySwitch switchProperty(trackModeSw);
                if (wvs0.isNameMatch("TRACK_SIDEREAL")) {
                    if (switchProperty[j0].getState()==ISS_ON) {
                        doSetCustomTrack=true;
                        break;
                    }
                }
            }
         
            int j=-1;
            for (auto &wvs :trackModeSw) {
                j++;
                if ( (raRate==0.0 && wvs.isNameMatch("TRACK_SIDEREAL")) || (raRate!=0.0 && wvs.isNameMatch("TRACK_CUSTOM")) ) {
                    
                    double raRate1 = 15.041067 - 15.0 * raRate; 
                    
                    // disable tracking, if active
                    bool trackingWasActive = false;     
                    auto trackState = m_Device.getSwitch("TELESCOPE_TRACK_STATE");
                    if (trackState) {
                        std::lock_guard<std::mutex> lock(m_Mutex);
                        if ( !m_RigthAscesionRateSignInitDone || std::signbit(raRate1) != m_RightAscensionRateSign ) 
                        {
                            if (trackState[0].getState()==ISS_ON) trackingWasActive=true;
                            if (trackingWasActive) {
                                INDI::PropertySwitch switchProperty(trackState);
                                switchProperty.reset();
                                switchProperty[1].setState(ISS_ON);
                                // Request to send the switch to the device
                                requestNewSwitch (switchProperty);
                                waitForTrackingCompleted(false);
                            }
                        } 
                    }       

                    if (doSetCustomTrack) {
                        INDI::PropertySwitch switchProperty(trackModeSw);
                        switchProperty.reset();
                        switchProperty[j].setState(ISS_ON);
                        requestNewSwitch(switchProperty);
                        waitForTrackModeCompleted(j);
                    }

                    auto trackRate = m_Device.getNumber("TELESCOPE_TRACK_RATE");
                    if (trackRate)
                    {
                        INDI::PropertyNumber numberProperty(trackRate);
                        for (auto &num : numberProperty)
                        {
                            if (num.isNameMatch("TRACK_RATE_RA"))
                                num.setValue(raRate1);
                        }
                        // Request to send the rate to the device
                        requestNewNumber(numberProperty);
                        
                        // enable tracking, if it was disabled before
                        if (trackState && trackingWasActive) {
                            INDI::PropertySwitch switchProperty(trackState);
                            switchProperty.reset();
                            switchProperty[0].setState(ISS_ON);
                            // Request to send the switch to the device
                            requestNewSwitch(switchProperty);
                            waitForTrackingCompleted(true);
                            // Request to send again the rate to the device, after tracking reenabled
                            requestNewNumber(numberProperty);                            
                        } 
                        
                        // Update the member variable (keep Indi value here)
                        {
                            std::lock_guard<std::mutex> lock(m_Mutex);
                            m_RightAscensionRate = raRate1;
                            m_RightAscensionRateAlpaca = raRate;
                            if (raRate1 != 0.0) {
                                m_RightAscensionRateSign = std::signbit(raRate1);
                                m_RigthAscesionRateSignInitDone = true;
                            }
                        }

                        success = true;
                        break;
                    }
                  
                }
            }
        }

    }
    catch (const std::exception &e)
    {
        DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Failed to parse SetRightAscensionRate request: %s",
                     e.what());
    }

    sendResponseStatus(res, success, success ? "" : "Failed to set right ascension rate");
}

void TelescopeBridge::waitForTrackingCompleted(bool tracking)
{
    auto startTime = std::chrono::steady_clock::now();
    const auto timeout = std::chrono::seconds(5);
    while (true)
    {
        // Wait
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (std::chrono::steady_clock::now() - startTime > timeout)
        {
            //DEBUGDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_WARNING, "waitForTrackingCompleted timeout");  
            break; // timeout
        }
        else
        {
            auto trackStateCheck = m_Device.getSwitch("TELESCOPE_TRACK_STATE");
            if (trackStateCheck)
            {
                if (trackStateCheck[tracking ? 0 : 1].getState() == ISS_ON)
                {
                    // tracking true: tracking is now on
                    // tracking false: tracking is now off  
                    m_IsTracking=tracking;                
                    break;
                }
            }
        }
    }
}

void TelescopeBridge::waitForTrackModeCompleted(int trackMode)
{
    auto startTime = std::chrono::steady_clock::now();
    const auto timeout = std::chrono::seconds(5);
    while (true)
    {
        // Wait
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (std::chrono::steady_clock::now() - startTime > timeout)
        {
            //DEBUGDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_WARNING, "waitForTrackModeCompleted timeout");  
            break; // timeout
        }
        else
        {
            auto trackModeCheck = m_Device.getSwitch("TELESCOPE_TRACK_MODE");
            if (trackModeCheck)
            {
                if (trackModeCheck[trackMode].getState() == ISS_ON)
                {
                    // track mode is now on           
                    break;
                }
            }
        }
    }
}

void TelescopeBridge::handleSetDeclinationRate(const httplib::Request &req, httplib::Response &res)
{
    bool success = false;
    try
    {
        // Parse form-urlencoded data from request body
        std::map<std::string, std::string> formData;
        DeviceManager::parseFormUrlEncodedBody(req.body, formData);

        // Check if required parameters exist
        if (formData.find("DeclinationRate") == formData.end())
        {
            sendResponseStatus(res, false, "Missing DeclinationRate parameter");
            return;
        }

        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            if (m_TrackingRateAlpaca!=0){
                sendResponseStatus(res, false, "Declination rate can be set only in sidereal tracking mode",1035);  // InvalidOperationException
                return;
            }        
        }
        
        // Convert DeclinationRate value to double
        double decRate = std::stod(formData["DeclinationRate"]);

        // Set Tracking mode to CUSTOM, if it SIDEREAL, do not set it if it is already CUSTOM, throw exception otherwise (lunar and solar tracking)
        auto trackModeSw = m_Device.getSwitch("TELESCOPE_TRACK_MODE");
        if (trackModeSw) {

            bool doSetCustomTrack = false;
            int j0=-1;
            for (auto &wvs0 :trackModeSw) {
                j0++;
                INDI::PropertySwitch switchProperty(trackModeSw);
                if (wvs0.isNameMatch("TRACK_SIDEREAL")) {
                    if (switchProperty[j0].getState()==ISS_ON) {
                        doSetCustomTrack=true;
                        break;
                    }
                }
            }

            int j=-1;
            for (auto &wvs :trackModeSw) {
                j++;
                if (wvs.isNameMatch("TRACK_CUSTOM")) {

                    // detect PIER side and also change sign when PIER side is WEST
                    double sign=1.0; 
                    auto pierSideSw = m_Device.getSwitch("TELESCOPE_PIER_SIDE");
                    if (pierSideSw) {
                        for (auto wvsp:pierSideSw) {
                            if (wvsp.isNameMatch("PIER_WEST"))
                                if (wvsp.getState()==ISS_ON) {
                                    sign=-1.0;
                                    break;
                                }
                        }
                    }                    
                    double decRate1 = sign * decRate;

                    // disable tracking, if active
                    bool trackingWasActive = false;            
                    auto trackState = m_Device.getSwitch("TELESCOPE_TRACK_STATE");
                    if (trackState) {
                        std::lock_guard<std::mutex> lock(m_Mutex);
                        if ( !m_DeclinationRateSignInitDone || std::signbit(decRate1)!=m_DeclinationRateSign ) 
                        {
                            if (trackState[0].getState()==ISS_ON) trackingWasActive=true;
                            if (trackingWasActive) {
                                INDI::PropertySwitch switchProperty(trackState);
                                switchProperty.reset();
                                switchProperty[1].setState(ISS_ON);
                                // Request to send the switch to the device
                                requestNewSwitch (switchProperty);
                                waitForTrackingCompleted(false);
                            }
                        }
                    }
                    
                    if (doSetCustomTrack) {
                        INDI::PropertySwitch switchProperty(trackModeSw);
                        switchProperty.reset();
                        switchProperty[j].setState(ISS_ON);
                        requestNewSwitch(switchProperty);
                        waitForTrackModeCompleted(j);
                    }

                    auto trackRate = m_Device.getNumber("TELESCOPE_TRACK_RATE");
                    if (trackRate)
                    {
                        INDI::PropertyNumber numberProperty(trackRate);
                        for (auto &num : numberProperty)
                        {
                            if (num.isNameMatch("TRACK_RATE_DE"))
                                num.setValue(decRate1);
                        }
                        // Request to send the rate to the device
                        requestNewNumber(numberProperty);

                        // enable tracking, if it was disabled before
                        if (trackState && trackingWasActive) {
                            INDI::PropertySwitch switchProperty(trackState);
                            switchProperty.reset();
                            switchProperty[0].setState(ISS_ON);
                            // Request to send the switch to the device
                            requestNewSwitch(switchProperty);
                            waitForTrackingCompleted(true);
                            // Request to send again the rate to the device, after tracking reenabled
                            requestNewNumber(numberProperty);                            
                        } 

                        // Update the member variable (keep Indi value here)
                        {
                            std::lock_guard<std::mutex> lock(m_Mutex);
                            m_DeclinationRate = decRate1;
                            m_DeclinationRateAlpaca = decRate;
                            if (decRate1 != 0.0) {
                                m_RightAscensionRateSign = std::signbit(decRate1);
                                m_DeclinationRateSignInitDone=true;
                            }
                        }

                        success = true;
                        break;
                    }
                  
                }
            }
        }

    }
    catch (const std::exception &e)
    {
        DEBUGFDEVICE(m_Device.getDeviceName(), INDI::Logger::DBG_ERROR, "Failed to parse SetDeclinationRate request: %s",
                     e.what());
    }

    sendResponseStatus(res, success, success ? "" : "Failed to set declination rate");
}

// Equatorial System
void TelescopeBridge::handleEquatorialSystem(const httplib::Request &req, httplib::Response &res)
{
    INDI_UNUSED(req);
    std::lock_guard<std::mutex> lock(m_Mutex);
    sendResponseValue(res, 1);
}

// Site Information
void TelescopeBridge::handleSiteLatitude(const httplib::Request &req, httplib::Response &res)
{
    auto geoCoord = m_Device.getNumber("GEOGRAPHIC_COORD");
    if (!geoCoord.isValid())
    {
        sendResponseValue(res, 0.0, false, "GEOGRAPHIC_COORD property not found");
        return;
    }

    // Handle PUT request to set site latitude
    if (req.method == "PUT")
    {
        try
        {
            // Parse form-urlencoded data from request body
            std::map<std::string, std::string> formData;
            DeviceManager::parseFormUrlEncodedBody(req.body, formData);

            // Check if SiteLatitude parameter exists
            if (formData.find("SiteLatitude") == formData.end())
            {
                sendResponseValue(res, 0.0, false, "Missing SiteLatitude parameter");
                return;
            }

            // Convert SiteLatitude value to double
            double latitude = std::stod(formData["SiteLatitude"]);

            if (latitude < -90.0 || latitude > 90.0) {
                sendResponseStatus(res,false,"Latitude not valid: "+std::to_string(latitude),1025);
            }
            else {
                // Update the GEOGRAPHIC_COORD property
                INDI::PropertyNumber numberProperty(geoCoord);
                for (auto &num : numberProperty)
                {
                    if (num.isNameMatch("LAT"))
                        num.setValue(latitude);
                }

                // Request to send the updated property to the device
                requestNewNumber(numberProperty);
                sendResponseValue(res, latitude);
            }
        }
        catch (const std::exception &e)
        {
            sendResponseValue(res, 0.0, false, std::string("Invalid request: ") + e.what());
        }
    }
    else
    {
        // GET request - return current latitude
        double latitude = 0.0;
        INDI::PropertyNumber numberProperty(geoCoord);
        for (auto &num : numberProperty)
        {
            if (num.isNameMatch("LAT"))
            {
                latitude = num.getValue();
                break;
            }
        }
        sendResponseValue(res, latitude);
    }
}

void TelescopeBridge::handleSiteLongitude(const httplib::Request &req, httplib::Response &res)
{
    auto geoCoord = m_Device.getNumber("GEOGRAPHIC_COORD");
    if (!geoCoord.isValid())
    {
        sendResponseValue(res, 0.0, false, "GEOGRAPHIC_COORD property not found");
        return;
    }

    // Handle PUT request to set site longitude
    if (req.method == "PUT")
    {
        try
        {
            // Parse form-urlencoded data from request body
            std::map<std::string, std::string> formData;
            DeviceManager::parseFormUrlEncodedBody(req.body, formData);

            // Check if SiteLongitude parameter exists
            if (formData.find("SiteLongitude") == formData.end())
            {
                sendResponseValue(res, 0.0, false, "Missing SiteLongitude parameter");
                return;
            }

            // Convert SiteLongitude value to double
            double longitude = std::stod(formData["SiteLongitude"]);

            if (longitude < -180.0 || longitude > 180.0) {
                sendResponseStatus(res,false,"Longitude not valid: "+std::to_string(longitude),1025);
            }
            else {
                // Update the GEOGRAPHIC_COORD property
                INDI::PropertyNumber numberProperty(geoCoord);
                for (auto &num : numberProperty)
                {
                    if (num.isNameMatch("LONG"))
                        num.setValue(longitude);
                }

                // Request to send the updated property to the device
                requestNewNumber(numberProperty);
                sendResponseValue(res, longitude);
            }
        }
        catch (const std::exception &e)
        {
            sendResponseValue(res, 0.0, false, std::string("Invalid request: ") + e.what());
        }
    }
    else
    {
        // GET request - return current longitude
        double longitude = 0.0;
        INDI::PropertyNumber numberProperty(geoCoord);
        for (auto &num : numberProperty)
        {
            if (num.isNameMatch("LONG"))
            {
                longitude = num.getValue();
                break;
            }
        }
        sendResponseValue(res, longitude);
    }
}

void TelescopeBridge::handleSiteElevation(const httplib::Request &req, httplib::Response &res)
{
    auto geoCoord = m_Device.getNumber("GEOGRAPHIC_COORD");
    if (!geoCoord.isValid())
    {
        sendResponseValue(res, 0.0, false, "GEOGRAPHIC_COORD property not found");
        return;
    }

    // Handle PUT request to set site elevation
    if (req.method == "PUT")
    {
        try
        {
            // Parse form-urlencoded data from request body
            std::map<std::string, std::string> formData;
            DeviceManager::parseFormUrlEncodedBody(req.body, formData);

            // Check if SiteElevation parameter exists
            if (formData.find("SiteElevation") == formData.end())
            {
                sendResponseValue(res, 0.0, false, "Missing SiteElevation parameter");
                return;
            }

            // Convert SiteElevation value to double
            double elevation = std::stod(formData["SiteElevation"]);

            if (elevation < -300.0 || elevation > 10000.0) {
                sendResponseStatus(res,false,"Elevation not valid: "+std::to_string(elevation),1025);
            }
            else {
                // Update the GEOGRAPHIC_COORD property
                INDI::PropertyNumber numberProperty(geoCoord);
                for (auto &num : numberProperty)
                {
                    if (num.isNameMatch("ELEV"))
                        num.setValue(elevation);
                }

                // Request to send the updated property to the device
                requestNewNumber(numberProperty);
                sendResponseValue(res, elevation);
            }
        }
        catch (const std::exception &e)
        {
            sendResponseValue(res, 0.0, false, std::string("Invalid request: ") + e.what());
        }
    }
    else
    {
        // GET request - return current elevation
        double elevation = 0.0;
        INDI::PropertyNumber numberProperty(geoCoord);
        for (auto &num : numberProperty)
        {
            if (num.isNameMatch("ELEV"))
            {
                elevation = num.getValue();
                break;
            }
        }
        sendResponseValue(res, elevation);
    }
}
